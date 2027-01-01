/* JVC D-ILA projector over LAN for Harmony-NG: DLA-X7900 and the other models that use the same
 * control protocol (DLA-X5900, DLA-X9900, ...).
 *
 * Protocol, from the JVC user guide of the DLA-X9900BE / X7900BE / X5900BE (chapters "TCP/IP
 * Connection", "Command Format" and "Remote Control Code"):
 *   - Frame: header, unit ID 89 01, command (2 bytes), data, 0x0A
 *   - Header 21 operation (set), 3F reference (get), 40 response, 06 ACK
 *   - Handshake: the projector sends PJ_OK, the controller answers PJREQ, the projector PJACK
 *     (within 5 seconds). A projector that sends no PJ_OK is used without the handshake.
 * The port is not printed in that guide; 20554 is the usual JVC LAN control port. Each command
 * opens its own connection, so the projector is free again for other controllers afterwards. */
#include "plugin.h"
#include "hub_devices.h"

#define ID "jvc-projector"
#define DEFAULT_PORT 20554

#ifndef CONNECT_MS
#define CONNECT_MS 2000
#endif
#ifndef GREET_MS
#define GREET_MS 2000 /* PJ_OK must come this soon; otherwise the projector has no handshake */
#endif
#ifndef PJACK_MS
#define PJACK_MS 4000 /* the guide asks for 5 seconds: stay inside them */
#endif
#ifndef ANSWER_MS
#define ANSWER_MS 1500
#endif
#ifndef PENDING_STEP_MS
#define PENDING_STEP_MS 3000
#endif
#ifndef PENDING_MAX_MS
#define PENDING_MAX_MS 120000 /* cool-down is about 100 s, and power-off is refused for 60 s after on */
#endif

#ifndef INPUT_MAX_MS
#define INPUT_MAX_MS 90000 /* how long after a power-on an input is repeated */
#endif

#define RX_MAX 256

/* Power state for the Hub */
#define MAX_DEVS 4
#ifndef STATE_POLL_MS
#define STATE_POLL_MS 10000
#endif
#ifndef STATE_GONE_MS
#define STATE_GONE_MS 30000 /* a projector that does not answer: each try holds up the commands */
#endif
#ifndef STATE_FAST_MS
#define STATE_FAST_MS 2000
#endif
#ifndef REPORT_GAP_MS
#define REPORT_GAP_MS 2000 /* the Hub drops a report that follows another too soon */
#endif
#define STATE_FAST_FOR_MS 20000 /* after a power command */
#define STATE_FAILS 3           /* so many unanswered requests in a row: unknown */
#ifndef HEARTBEAT_MS
#define HEARTBEAT_MS 25000
#endif

/* Remote control codes, as in the guide's table: four characters, sent as the data of "RC" */
typedef struct {
    const char *name;
    const char *code;
} Remote;

static const Remote kRemote[] = {
    {"Menu", "732E"},         {"OK", "732F"},          {"Back", "7303"},        {"Hide", "731D"},
    {"Up", "7301"},           {"Down", "7302"},        {"Left", "7336"},        {"Right", "7334"},
    {"Info", "7374"},         {"AdvancedMenu", "7373"}, {"LensControl", "7330"}, {"LensAperture", "7320"},
    {"Anamorphic", "73C5"},   {"Mode1", "73D8"},       {"Mode2", "73D9"},       {"Mode3", "73DA"},
    {"Natural", "736A"},      {"Cinema", "7368"},      {"PictureMode", "73F4"}, {"ColorProfile", "7388"},
    {"GammaSettings", "73F5"}, {"MPC", "73F0"},        {"CMD", "738A"},         {"Gamma", "7375"},
    {"ColorTemp", "7376"},    {"ThreeDFormat", "73D6"}, {"PicAdj", "7372"},
};

/* Mask and lens memory, sent as code and value: ISMA 0 Custom 1, 1 Custom 2, 2 Off, 3 Custom 3.
 * INML 0 to 9 loads lens memory 1 to 10. Not in the X7900 guide: the mask values are from JVC's
 * external control specification of 2015 (X7000 generation), INML's from pyjvcprojector. */
typedef struct {
    const char *name;
    const char *text;
} Setting;

static const Setting kSetting[] = {
    {"MaskOff", "ISMA2"},        {"MaskCustom1", "ISMA0"},    {"MaskCustom2", "ISMA1"},    {"MaskCustom3", "ISMA3"},
    {"LensMemory1", "INML0"},    {"LensMemory2", "INML1"},    {"LensMemory3", "INML2"},    {"LensMemory4", "INML3"},
    {"LensMemory5", "INML4"},    {"LensMemory6", "INML5"},    {"LensMemory7", "INML6"},    {"LensMemory8", "INML7"},
    {"LensMemory9", "INML8"},    {"LensMemory10", "INML9"},
};

static const char *setting_text(const char *name) {
    for (size_t i = 0; i < sizeof(kSetting) / sizeof(kSetting[0]); i++) {
        if (plg_streq(name, kSetting[i].name)) return kSetting[i].text;
    }
    return NULL;
}

static char s_host[64];
static int s_port = DEFAULT_PORT;

/* A power change the projector has not confirmed yet: it is repeated while it is not reached.
 * It keeps its own address: a command for a second projector must not redirect it. */
static int s_pending;
static char s_phost[64];
static int s_pport;
static char s_target; /* '1' on, '0' off */
static uint64_t s_deadline;
static uint64_t s_next;

/* An input chosen while the projector warms up: repeated until it is acknowledged */
static const char *s_input; /* "6" HDMI 1, "7" HDMI 2, NULL none */
static uint64_t s_input_end;
static uint64_t s_on_until; /* a power-on for s_phost was sent less than INPUT_MAX_MS ago */

/* Operation frame for a code and its data as text, e.g. "IP6" or "ISMA0" */
static size_t frame_text(unsigned char *out, const char *text) {
    size_t n = 0;
    out[n++] = 0x21;
    out[n++] = 0x89;
    out[n++] = 0x01;
    for (; *text && n < 30; text++) out[n++] = (unsigned char)*text;
    out[n++] = 0x0A;
    return n;
}

static size_t frame_ref(unsigned char *out, char c0, char c1) {
    out[0] = 0x3F;
    out[1] = 0x89;
    out[2] = 0x01;
    out[3] = (unsigned char)c0;
    out[4] = (unsigned char)c1;
    out[5] = 0x0A;
    return 6;
}

/* Reads text into buf (NUL-terminated) until one of the needles is in it. Index of the needle,
 * -1 on timeout or error. */
static int wait_text(int fd, char *buf, size_t cap, int ms, const char *const *needles, int count) {
    uint64_t end = plg_mono_ms() + (uint64_t)ms;
    for (;;) {
        for (int i = 0; i < count; i++) {
            if (strstr(buf, needles[i])) return i;
        }
        uint64_t now = plg_mono_ms();
        if (now >= end) return -1;
        size_t len = strlen(buf);
        if (len + 1 >= cap) return -1;
        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        int pr = poll(&pfd, 1, (int)(end - now));
        if (pr < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (pr == 0) continue;
        ssize_t n = recv(fd, buf + len, cap - 1 - len, 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n <= 0) return -1;
        buf[len + (size_t)n] = '\0';
    }
}

/* Offset of the first frame of this type (06 ACK, 40 response) and unit that ends with 0x0A, or -1 */
static int find_reply(const unsigned char *b, size_t n, unsigned char type) {
    for (size_t i = 0; i + 3 < n; i++) {
        if (b[i] == type && b[i + 1] == 0x89 && b[i + 2] == 0x01) {
            for (size_t j = i + 3; j < n; j++) {
                if (b[j] == 0x0A) return (int)i;
            }
        }
    }
    return -1;
}

/* Reads until a reply is in buf. Its offset, -1 on timeout. *len gets the bytes read. */
static int wait_reply(int fd, unsigned char *buf, size_t cap, int ms, size_t *len, unsigned char type) {
    uint64_t end = plg_mono_ms() + (uint64_t)ms;
    size_t got = 0;
    for (;;) {
        int off = find_reply(buf, got, type);
        if (off >= 0) {
            *len = got;
            return off;
        }
        uint64_t now = plg_mono_ms();
        if (now >= end || got >= cap) break;
        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        int pr = poll(&pfd, 1, (int)(end - now));
        if (pr < 0 && errno != EINTR) break;
        if (pr <= 0) continue;
        ssize_t n = recv(fd, buf + got, cap - got, 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n <= 0) break;
        got += (size_t)n;
    }
    *len = got;
    return -1;
}

/* One connection: handshake, the frame, the reply. 1 when a reply came (in resp, from index 0),
 * 0 when the projector did not answer, -1 when it could not be reached or refused us (why). */
static int session(const char *host, int port, const unsigned char *frame, size_t flen,
                   unsigned char *resp, size_t rcap, size_t *rlen, char *why, size_t why_sz) {
    *rlen = 0;
    int fd = plg_tcp_connect(host, port, CONNECT_MS);
    if (fd < 0) {
        snprintf(why, why_sz, "projector not reachable: check power, IP and LAN cable (ECO Mode must be Off)");
        return -1;
    }
    char greet[64] = "";
    static const char *const hello[] = {"PJ_OK", "PJ_NG", "PJNAK"};
    int k = wait_text(fd, greet, sizeof(greet), GREET_MS, hello, 3);
    if (k == 0) {
        static const char *const answer[] = {"PJACK", "PJNAK", "PJ_NG"};
        if (plg_send_all(fd, "PJREQ", 5) != 0) {
            close(fd);
            snprintf(why, why_sz, "could not answer the projector's handshake");
            return -1;
        }
        if (wait_text(fd, greet, sizeof(greet), PJACK_MS, answer, 3) != 0) {
            close(fd);
            snprintf(why, why_sz, "projector refused the LAN connection (PJNAK): check its network control settings");
            return -1;
        }
    } else if (k > 0) {
        close(fd);
        snprintf(why, why_sz, "projector refused the connection (PJ_NG)");
        return -1;
    }
    if (plg_send_all(fd, frame, flen) != 0) {
        close(fd);
        snprintf(why, why_sz, "could not send to the projector");
        return -1;
    }
    size_t len = 0;
    /* An operation (21) is answered by an ACK, a reference (3F) by an ACK and then the response */
    int off = wait_reply(fd, resp, rcap, ANSWER_MS, &len, frame[0] == 0x3F ? 0x40 : 0x06);
    close(fd);
    if (off < 0) return 0;
    memmove(resp, resp + off, len - (size_t)off);
    *rlen = len - (size_t)off;
    return 1;
}

static int is_ack(const unsigned char *r, size_t n) {
    return n >= 3 && r[0] == 0x06 && r[1] == 0x89 && r[2] == 0x01;
}

/* Sends one operation. 1 when the projector acknowledged it, 0 when it gave no ACK, -1 when it
 * could not be reached (why). */
static int send_text(const char *host, int port, const char *text, char *why, size_t why_sz) {
    unsigned char f[32], r[RX_MAX];
    size_t flen = frame_text(f, text), rl = 0;
    int s = session(host, port, f, flen, r, sizeof(r), &rl, why, why_sz);
    if (s < 0) return -1;
    return s == 1 && is_ack(r, rl) ? 1 : 0;
}

static int send_op(const char *host, int port, char c0, char c1, const char *data, char *why, size_t why_sz) {
    char text[16];
    snprintf(text, sizeof(text), "%c%c%s", c0, c1, data);
    return send_text(host, port, text, why, why_sz);
}

/* Power state of the projector: '0' standby, '1' on, '2' cool-down, '3' warming up, '4' error */
static int query_power(const char *host, int port, char *val, char *why, size_t why_sz) {
    unsigned char f[6], r[RX_MAX];
    size_t rl = 0;
    frame_ref(f, 'P', 'W');
    int s = session(host, port, f, sizeof(f), r, sizeof(r), &rl, why, why_sz);
    if (s < 0) return -1;
    if (s == 0) {
        snprintf(why, why_sz, "projector did not answer the status request");
        return -1;
    }
    if (rl < 7 || r[0] != 0x40 || r[3] != 'P' || r[4] != 'W') {
        snprintf(why, why_sz, "unexpected answer from the projector");
        return -1;
    }
    *val = (char)r[5];
    return 0;
}

/* Cool-down counts as off: repeating "off" there would undo a power-on with the JVC remote */
static int power_reached(char state, char target) {
    return target == '1' ? state == '1' : state == '0' || state == '2';
}

static int same_projector(void) {
    return s_pport == s_port && strcmp(s_phost, s_host) == 0;
}

/* Called while something is owed: asks the state, then repeats what the projector did not take */
static void pending_step(void) {
    uint64_t now = plg_mono_ms();
    char v = 0, why[128] = "";
    if (s_pending && now >= s_deadline) {
        s_pending = 0;
        printf("[-] " ID ": power %s not reached after %d s\n", s_target == '1' ? "on" : "off", PENDING_MAX_MS / 1000);
    }
    if (s_input && !s_pending && now >= s_input_end) {
        s_input = NULL;
        printf("[-] " ID ": the projector did not accept the input\n");
    }
    if ((s_pending || s_input) && query_power(s_phost, s_pport, &v, why, sizeof(why)) == 0) {
        if (v == '4') {
            s_pending = 0;
            s_input = NULL;
            printf("[-] " ID ": projector reports an error\n");
        } else if (s_pending && power_reached(v, s_target)) {
            s_pending = 0;
            s_input_end = plg_mono_ms() + INPUT_MAX_MS;
            s_on_until = s_target == '1' ? s_input_end : 0;
            printf("[+] " ID ": power %s reached\n", s_target == '1' ? "on" : "off");
        } else if (s_pending && (v == '0' || v == '1')) {
            send_op(s_phost, s_pport, 'P', 'W', s_target == '1' ? "1" : "0", why, sizeof(why));
        }
        if (s_input && v == '1' && send_op(s_phost, s_pport, 'I', 'P', s_input, why, sizeof(why)) == 1) {
            printf("[+] " ID ": input selected\n");
            s_input = NULL;
        }
    }
    s_next = plg_mono_ms() + PENDING_STEP_MS;
}

/* ---- Power state for the Hub: devices with the setting "Its plugin reports it" ---- */

typedef struct {
    char id[64], host[64];
    int port;
    int known;       /* 1 once the projector answered, or failed often enough to say so */
    int available;
    int fails;       /* unanswered requests in a row */
    const char *power;
    uint64_t next;   /* when to ask again */
} state_dev_t;

static inv_t s_inv = {.fd = -1};
static state_dev_t s_dev[MAX_DEVS], s_found[MAX_DEVS];
static int s_ndev, s_nfound;
static int s_dirty, s_told; /* something to report; the last report had a device */
static uint64_t s_reported, s_fast_until;

/* One device of the Hub's list */
static void inv_device(const char *dev, const char *cfg) {
    char v[64];
    plg_json_str(dev, "plugin", v, sizeof(v));
    if (!plg_streq(v, ID)) return;
    plg_json_str(dev, "stateSource", v, sizeof(v));
    if (!plg_streq(v, "plugin") || s_nfound == MAX_DEVS) return;
    state_dev_t *d = &s_found[s_nfound];
    memset(d, 0, sizeof(*d));
    d->power = "unknown";
    plg_json_str(dev, "id", d->id, sizeof(d->id));
    plg_json_str(cfg, "host", d->host, sizeof(d->host));
    if (!d->host[0]) plg_json_str(cfg, "ip_address", d->host, sizeof(d->host));
    d->port = (int)plg_json_num(cfg, "port", DEFAULT_PORT, 1, 65535);
    if (d->id[0] && d->host[0]) s_nfound++;
}

/* The whole list was read: a device that is still the same keeps its state */
static void inv_done(void) {
    int same = 0;
    for (int i = 0; i < s_nfound; i++) {
        for (int k = 0; k < s_ndev; k++) {
            if (!plg_streq(s_found[i].id, s_dev[k].id) || !plg_streq(s_found[i].host, s_dev[k].host) ||
                s_found[i].port != s_dev[k].port) continue;
            s_found[i] = s_dev[k];
            same++;
            break;
        }
    }
    if (same != s_nfound || s_nfound != s_ndev) {
        printf("[*] " ID ": reporting the state of %d device(s)\n", s_nfound);
        s_dirty = 1;
    }
    memcpy(s_dev, s_found, sizeof(s_dev));
    s_ndev = s_nfound;
}

/* Warming up counts as on, cool-down as off. Any failure is waited out: the projector takes one
 * connection at a time, so another controller can keep it busy. */
static void state_ask(state_dev_t *d) {
    char v = 0, why[128] = "";
    int ok = query_power(d->host, d->port, &v, why, sizeof(why)) == 0;
    uint64_t now = plg_mono_ms();
    d->fails = ok ? 0 : d->fails + 1;
    d->next = now + (now < s_fast_until ? STATE_FAST_MS : d->fails >= STATE_FAILS ? STATE_GONE_MS : STATE_POLL_MS);
    if (!ok && d->fails < STATE_FAILS) return;
    const char *power = !ok ? "unknown" : v == '1' || v == '3' ? "on" : v == '0' || v == '2' ? "off" : "unknown";
    if (d->known && d->available == ok && plg_streq(d->power, power)) return;
    d->known = 1;
    d->available = ok;
    d->power = power;
    s_dirty = 1;
    printf("[*] " ID ": %s is %s%s%s\n", d->host, power, ok ? "" : ": ", why);
}

/* After a command the state changes soon: ask more often for a while */
static void state_soon(void) {
    uint64_t now = plg_mono_ms();
    s_fast_until = now + STATE_FAST_FOR_MS;
    for (int i = 0; i < s_ndev; i++) s_dev[i].next = now + STATE_FAST_MS;
}

/* Every device goes into each report: the Hub takes one left out as unknown */
static void state_report(int fd) {
    for (int i = 0; i < s_ndev; i++) {
        if (!s_dev[i].known) continue;
        hub_state_t h = {.id = s_dev[i].id, .available = s_dev[i].available, .power = s_dev[i].power, .volume = -1, .muted = -1};
        hub_state_add(&h);
    }
    hub_state_send(fd, ID);
    s_reported = plg_mono_ms();
    s_told = s_ndev > 0;
    s_dirty = 0;
}

/* One request at most, so that a command never waits for more than that */
static void state_step(int fd) {
    for (int i = 0; i < s_ndev; i++) {
        if (plg_mono_ms() < s_dev[i].next) continue;
        state_ask(&s_dev[i]);
        break;
    }
    int known = 0;
    for (int i = 0; i < s_ndev; i++) known += s_dev[i].known;
    if (!known && (s_ndev || !s_told)) return; /* nothing to tell yet; an empty report only once all are gone */
    if (!s_reported || plg_mono_ms() >= s_reported + (s_dirty ? REPORT_GAP_MS : HEARTBEAT_MS)) state_report(fd);
}

static void power_cmd(int fd, const plg_msg_t *m, char target) {
    char v = 0, why[128] = "";
    int r = send_op(s_host, s_port, 'P', 'W', target == '1' ? "1" : "0", why, sizeof(why));
    if (r < 0) {
        plg_reply(fd, m, 0, why);
        return;
    }
    state_soon();
    /* The newest power command wins; an input still owed belonged to the older one */
    uint64_t now = plg_mono_ms();
    snprintf(s_phost, sizeof(s_phost), "%s", s_host);
    s_pport = s_port;
    s_target = target;
    s_input = NULL;
    s_deadline = now + PENDING_MAX_MS;
    s_next = now + PENDING_STEP_MS;
    s_on_until = target == '1' ? s_deadline : 0;
    /* A projector that already is in this state gives no ACK */
    s_pending = r == 1 || query_power(s_host, s_port, &v, why, sizeof(why)) != 0 || !power_reached(v, target);
    if (r == 1 || !s_pending) plg_reply(fd, m, 1, NULL);
    else printf("[*] " ID ": not accepted yet, the power change is repeated\n"); /* outcome open: no reply */
}

static void input_cmd(int fd, const plg_msg_t *m, const char *input) {
    char why[128] = "";
    int r = send_op(s_host, s_port, 'I', 'P', input, why, sizeof(why));
    if (r == 1) {
        if (same_projector()) s_input = NULL;
        plg_reply(fd, m, 1, NULL);
    } else if (r == 0 && same_projector() && plg_mono_ms() < s_on_until) {
        s_input = input;
        s_input_end = plg_mono_ms() + INPUT_MAX_MS;
        if (!s_pending) s_next = plg_mono_ms() + PENDING_STEP_MS;
        printf("[*] " ID ": warming up, the input is repeated\n");
    } else {
        plg_reply(fd, m, 0, r < 0 ? why : "projector did not accept the input (is it on?)");
    }
}

static void handle(int fd, const char *buf) {
    plg_msg_t m;
    plg_parse(buf, &m);
    if (m.stale || !m.command[0]) return;
    if (!m.host[0]) {
        plg_reply(fd, &m, 0, "missing projector IP address");
        return;
    }
    if (!plg_once(&m)) return; /* taps and presses only: a held button is not repeated */

    long port = plg_json_int(buf, "port", DEFAULT_PORT);
    if (port <= 0 || port > 65535) port = DEFAULT_PORT;
    snprintf(s_host, sizeof(s_host), "%s", m.host);
    s_port = (int)port;

    char why[128] = "";
    const char *cmd = m.command;
    if (plg_streq(cmd, "PowerOn")) {
        power_cmd(fd, &m, '1');
    } else if (plg_streq(cmd, "PowerOff")) {
        power_cmd(fd, &m, '0');
    } else if (plg_streq(cmd, "PowerToggle")) {
        char v = 0;
        if (query_power(s_host, s_port, &v, why, sizeof(why)) != 0) {
            plg_reply(fd, &m, 0, why);
        } else if (v == '2' || v == '3') {
            plg_reply(fd, &m, 0, "projector is cooling down or warming up");
        } else if (v == '4') {
            plg_reply(fd, &m, 0, "projector reports an error");
        } else {
            power_cmd(fd, &m, v == '1' ? '0' : '1');
        }
    } else if (plg_streq(cmd, "HDMI1") || plg_streq(cmd, "HDMI2")) {
        input_cmd(fd, &m, plg_streq(cmd, "HDMI1") ? "6" : "7");
    } else if (setting_text(cmd)) {
        /* Unlike remote keys, a refused setting is reported: the Hub shows it as failed */
        int r = send_text(s_host, s_port, setting_text(cmd), why, sizeof(why));
        if (r < 0) plg_reply(fd, &m, 0, why);
        else if (r == 1) plg_reply(fd, &m, 1, NULL);
        else plg_reply(fd, &m, 0, "projector did not accept the setting (is it on?)");
    } else {
        const char *code = NULL;
        for (size_t i = 0; i < sizeof(kRemote) / sizeof(kRemote[0]); i++) {
            if (plg_streq(cmd, kRemote[i].name)) {
                code = kRemote[i].code;
                break;
            }
        }
        if (!code) {
            printf("[-] " ID ": unknown command '%s'\n", cmd);
            plg_reply(fd, &m, 0, "unknown command");
            return;
        }
        int r = send_op(s_host, s_port, 'R', 'C', code, why, sizeof(why));
        if (r < 0) plg_reply(fd, &m, 0, why);
        else if (r == 1) plg_reply(fd, &m, 1, NULL);
        else printf("[-] " ID ": %s not acknowledged (projector off or in standby?)\n", cmd);
    }
}

int main(int argc, char **argv) {
    char path[128];
    int fd = plg_open(argc, argv, ID, path, sizeof(path));
    if (fd < 0) return 1;

    char buf[4096];
    int reports = getenv("HARMONY_HUB_SOCKET") != NULL;
    while (plg_running) {
        uint64_t now = plg_mono_ms();
        if (reports && s_inv.fd < 0 && now >= s_inv.next) {
            s_nfound = 0;
            inv_start(&s_inv);
        }
        int wait = 1000;
        if (s_pending || s_input) {
            int rem = s_next > now ? (int)(s_next - now) : 0;
            if (rem < wait) wait = rem;
        }
        for (int i = 0; i < s_ndev; i++) {
            int rem = s_dev[i].next > now ? (int)(s_dev[i].next - now) : 0;
            if (rem < wait) wait = rem;
        }
        struct pollfd p[2] = {{.fd = fd, .events = POLLIN}, {.fd = s_inv.fd, .events = s_inv.sent ? POLLIN : POLLOUT}};
        int pr = poll(p, 2, wait);
        if (pr < 0 && errno != EINTR) break;
        if (s_inv.fd >= 0 && inv_step(&s_inv, pr > 0 ? p[1].revents : 0, inv_device)) inv_done();
        int r = pr > 0 && p[0].revents ? plg_recv(fd, buf, sizeof(buf), 0) : 0;
        if (r < 0) break;
        if (r > 0) handle(fd, buf);
        if ((s_pending || s_input) && plg_mono_ms() >= s_next) pending_step();
        if (r == 0 && plg_running) state_step(fd); /* commands first */
    }
    if (s_inv.fd >= 0) close(s_inv.fd);

    close(fd);
    unlink(path);
    printf("[*] " ID ": stopped\n");
    return 0;
}
