#include <stdbool.h>
#include <stdio.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <string.h>
#include <errno.h>
#include <stdlib.h>
#include <unistd.h>
#include <time.h>
#include <pthread.h>
#include <signal.h>
#include <ctype.h>
#include <stdint.h>

/* === Part 3 needs raw terminal + terminal size === */
#include <termios.h>
#include <sys/ioctl.h>
#include <sys/select.h>

typedef enum MessageType {
    MSG_LOGIN        = 0,
    MSG_LOGOUT       = 1,
    MSG_MESSAGE_SEND = 2,
    MSG_MESSAGE_RECV = 10,
    MSG_DISCONNECT   = 12,
    MSG_SYSTEM       = 13,
    MSG_USERLIST     = 14
} message_type_t;

typedef struct __attribute__((packed)) Message {
    uint32_t type;
    uint32_t timestamp;
    char username[32];
    char message[1024];
} message_t;

typedef struct Settings {
    struct sockaddr_in server;
    bool quiet;
    bool tui;
    int socket_fd;
    bool running;
    char username[32];
} settings_t;

static settings_t settings = {0};

static volatile sig_atomic_t got_signal = 0;
static volatile sig_atomic_t server_disconnected = 0;

/* ========================== Theme (Discord-ish) ========================== */
/* Uses 256-color ANSI escapes. Looks great on most modern terminals. */

static const char *T_RESET   = "\033[0m";
static const char *T_DIM     = "\033[2m";
static const char *T_BOLD    = "\033[1m";

static const char *T_FG_TEXT = "\033[38;5;252m"; /* near-white */
static const char *T_FG_DIM  = "\033[38;5;245m"; /* gray */
static const char *T_FG_MUT  = "\033[38;5;240m"; /* darker gray */

static const char *T_FG_CYAN = "\033[38;5;81m";
static const char *T_FG_BLUE = "\033[38;5;75m";
static const char *T_FG_RED  = "\033[38;5;203m";
static const char *T_FG_YEL  = "\033[38;5;221m";
static const char *T_FG_GRN  = "\033[38;5;114m";

static const char *T_BG_BAR  = "\033[48;5;236m"; /* top bar bg */
static const char *T_BG_INP  = "\033[48;5;235m"; /* input bar bg */
static const char *T_BG_MEN  = "\033[48;5;52m";  /* mention background */

static const char *T_CLR_EOL = "\033[K";

/* ========================== Usage / CLI helpers ========================== */

static void print_usage(FILE *out) {
    fprintf(out,
        "usage: ./client [-h] [--port PORT] [--ip IP] [--domain DOMAIN] [--quiet] [--tui]\n"
        "\n"
        "mycord client\n"
        "\n"
        "options:\n"
        "  --help                show this help message and exit\n"
        "  --port PORT           port to connect to (default: 8080)\n"
        "  --ip IP               IP to connect to (default: \"127.0.0.1\")\n"
        "  --domain DOMAIN       Domain name to connect to (if domain is specified, IP must not be)\n"
        "  --quiet               do not perform alerts or mention highlighting\n"
        "  --tui                 enable text UI (input pinned to bottom, scroll with arrows)\n"
        "\n"
        "examples:\n"
        "  ./client --help\n"
        "  ./client --port 8080 --tui\n"
        "  ./client --ip 127.0.0.1 --port 8080\n"
        "  ./client --domain example.com --tui\n"
    );
}

/* ========================== Low-level IO helpers ========================== */

static ssize_t perform_full_write(const void *buf, size_t n) {
    const char *p = (const char *)buf;
    size_t total = 0;

    while (total < n) {
        ssize_t w = write(settings.socket_fd, p + total, n - total);
        if (w < 0) {
            if (errno == EINTR) {
                if (!settings.running) return -1;
                continue;
            }
            return -1;
        }
        if (w == 0) return -1;
        total += (size_t)w;
    }
    return (ssize_t)total;
}

static ssize_t perform_full_read(void *buf, size_t n) {
    char *p = (char *)buf;
    size_t total = 0;

    while (total < n) {
        ssize_t r = read(settings.socket_fd, p + total, n - total);
        if (r < 0) {
            if (errno == EINTR) {
                if (!settings.running) return -1;
                continue;
            }
            return -1;
        }
        if (r == 0) return 0; /* server closed */
        total += (size_t)r;
    }
    return (ssize_t)total;
}

/* ========================== Validation / formatting ========================== */

static int validate_outgoing_message(const char *msg, size_t len) {
    if (len == 0) {
        fprintf(stderr, "Error: message must not be empty\n");
        return -1;
    }
    if (len > 1023) {
        fprintf(stderr, "Error: message too long (max 1023 chars)\n");
        return -1;
    }

    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)msg[i];
        if (c == '\n' || c == '\r') {
            fprintf(stderr, "Error: message must not contain newlines\n");
            return -1;
        }
        if (c == '\0' || c >= 128 || !isprint(c)) {
            fprintf(stderr, "Error: message must be printable ASCII\n");
            return -1;
        }
    }
    return 0;
}

static void format_time(uint32_t unix_ts_host, char out[64]) {
    time_t t = (time_t)unix_ts_host;
    struct tm *tm_info = localtime(&t);
    if (tm_info) {
        strftime(out, 64, "%H:%M", tm_info); /* discord-y compact time */
    } else {
        strcpy(out, "00:00");
    }
}

/* ========================== Part 3: TUI state ========================== */

#define HISTORY_MAX 2000
#define LINE_MAX    1800

static pthread_mutex_t history_lock = PTHREAD_MUTEX_INITIALIZER;
static char *history[HISTORY_MAX];
static int history_count = 0;

static volatile sig_atomic_t tui_needs_redraw = 0;
static int scroll_offset = 0; /* 0 = bottom, >0 = scrolled up */

/* ---------- Connected users (members sidebar) ---------- */
#define USERS_MAX 256
#define USERNAME_MAX 32

static pthread_mutex_t users_lock = PTHREAD_MUTEX_INITIALIZER;
static char users[USERS_MAX][USERNAME_MAX];
static int users_count = 0;

/* Parse a comma-separated username list (from MSG_USERLIST) into `users`. */
static void users_update_from_csv(const char *csv) {
    pthread_mutex_lock(&users_lock);
    users_count = 0;

    const char *p = csv ? csv : "";
    while (*p && users_count < USERS_MAX) {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        if (len > 0) {
            if (len >= USERNAME_MAX) len = USERNAME_MAX - 1;
            memcpy(users[users_count], p, len);
            users[users_count][len] = '\0';
            users_count++;
        }
        if (!comma) break;
        p = comma + 1;
    }

    pthread_mutex_unlock(&users_lock);
    tui_needs_redraw = 1;
}

static struct termios orig_termios;
static bool raw_enabled = false;

static char *my_strdup(const char *s) {
    size_t n = strlen(s);
    char *p = (char *)malloc(n + 1);
    if (!p) return NULL;
    memcpy(p, s, n + 1);
    return p;
}

static void history_push(const char *line) {
    pthread_mutex_lock(&history_lock);

    if (history_count < HISTORY_MAX) {
        history[history_count++] = my_strdup(line);
    } else {
        free(history[0]);
        for (int i = 1; i < HISTORY_MAX; i++) {
            history[i - 1] = history[i];
        }
        history[HISTORY_MAX - 1] = my_strdup(line);
    }

    pthread_mutex_unlock(&history_lock);
    tui_needs_redraw = 1;
}

static void history_free_all(void) {
    pthread_mutex_lock(&history_lock);
    for (int i = 0; i < history_count; i++) free(history[i]);
    history_count = 0;
    pthread_mutex_unlock(&history_lock);
}

static void get_term_size(int *rows, int *cols) {
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0 && ws.ws_col > 0) {
        *rows = (int)ws.ws_row;
        *cols = (int)ws.ws_col;
        return;
    }
    *rows = 24;
    *cols = 80;
}

static void tui_write_str(const char *s) {
    (void)write(STDOUT_FILENO, s, strlen(s));
}

static void tui_clear_screen(void) {
    tui_write_str("\033[2J\033[H");
}

static void tui_hide_cursor(void) { tui_write_str("\033[?25l"); }
static void tui_show_cursor(void) { tui_write_str("\033[?25h"); }

static void tui_move_cursor(int row, int col) {
    char buf[64];
    snprintf(buf, sizeof(buf), "\033[%d;%dH", row, col);
    tui_write_str(buf);
}

static void enable_raw_mode(void) {
    if (raw_enabled) return;

    if (tcgetattr(STDIN_FILENO, &orig_termios) != 0) return;

    struct termios raw = orig_termios;

    /* raw-ish: character by character, keep ISIG so Ctrl+C works */
    raw.c_lflag &= (tcflag_t)~(ECHO | ICANON);
    raw.c_lflag |= ISIG;

    raw.c_iflag &= (tcflag_t)~(IXON | ICRNL);
    raw.c_oflag &= (tcflag_t)~(OPOST);

    raw.c_cc[VMIN]  = 0;
    raw.c_cc[VTIME] = 1; /* 0.1s */

    (void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
    raw_enabled = true;
}

static void disable_raw_mode(void) {
    if (!raw_enabled) return;
    (void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &orig_termios);
    raw_enabled = false;
}

/* ---------- ANSI-aware truncation ---------- */

/* Copy s into out, truncating to max_vis visible chars, preserving ANSI codes.
   Adds "…" if truncated. Always ensures reset at end. */
static void ansi_trunc(const char *s, char *out, size_t out_sz, int max_vis) {
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    if (!s) s = "";

    size_t o = 0;
    int vis = 0;
    bool truncated = false;

    for (size_t i = 0; s[i] && o + 8 < out_sz; i++) {
        if (s[i] == '\033' && s[i + 1] == '[') {
            /* copy escape sequence */
            size_t j = i;
            while (s[j] && !(s[j] == 'm' && j > i)) j++;
            if (s[j] == 'm') j++;

            size_t esc_len = j - i;
            if (o + esc_len >= out_sz) break;
            memcpy(out + o, s + i, esc_len);
            o += esc_len;
            out[o] = '\0';
            i = j - 1;
            continue;
        }

        if (vis >= max_vis) {
            truncated = true;
            break;
        }

        out[o++] = s[i];
        out[o] = '\0';
        vis++;
    }

    if (truncated && o + 8 < out_sz) {
        /* ellipsis + reset */
        out[o++] = (char)0xE2;
        out[o++] = (char)0x80;
        out[o++] = (char)0xA6; /* … */
        out[o] = '\0';
    }

    /* ensure reset so we don't “leak” styling */
    if (o + strlen(T_RESET) + 1 < out_sz) {
        strcat(out, T_RESET);
    }
}

/* ---------- Nice username colors (stable-ish hash) ---------- */
static const char *pick_name_color(const char *name) {
    /* a few pleasing Discord-like hues */
    static const char *palette[] = {
        "\033[38;5;81m",  /* cyan */
        "\033[38;5;75m",  /* blue */
        "\033[38;5;141m", /* purple */
        "\033[38;5;114m", /* green */
        "\033[38;5;221m", /* yellow */
        "\033[38;5;209m", /* orange */
        "\033[38;5;176m", /* pink */
    };
    unsigned h = 2166136261u;
    for (size_t i = 0; name && name[i]; i++) h = (h ^ (unsigned char)name[i]) * 16777619u;
    return palette[h % (sizeof(palette) / sizeof(palette[0]))];
}

/* ---------- Build a prettier chat line ---------- */
static void build_chat_line(const char *time_buf, const char *sender,
                            const char *msg_text,
                            char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    out[0] = '\0';

    /* Mention highlighting (keeps your behavior), but nicer */
    char mention_token[64];
    snprintf(mention_token, sizeof(mention_token), "@%s", settings.username);

    const char *name_color = pick_name_color(sender);

    /* Layout: "  │ 12:34  Name  message" */
    size_t used = 0;
    used += snprintf(out + used, (used < out_sz ? out_sz - used : 0),
                     "%s  │ %s%s%s  %s%s%s  %s",
                     T_FG_MUT,
                     T_DIM, T_FG_DIM, time_buf,
                     T_RESET,
                     name_color, sender,
                     T_FG_TEXT);

    if (settings.quiet) {
        used += snprintf(out + used, (used < out_sz ? out_sz - used : 0),
                         "%s%s", msg_text, T_RESET);
        return;
    }

    const char *p = msg_text;
    const char *hit = strstr(p, mention_token);

    while (hit != NULL && used + 16 < out_sz) {
        size_t chunk = (size_t)(hit - p);
        if (used + chunk >= out_sz) chunk = out_sz - used - 1;
        memcpy(out + used, p, chunk);
        used += chunk;
        out[used] = '\0';

        /* subtle “ping”: bell + highlighted @name */
        used += snprintf(out + used, (used < out_sz ? out_sz - used : 0),
                         "\a%s%s%s%s%s",
                         T_BG_MEN, T_FG_YEL, mention_token, T_RESET, T_FG_TEXT);

        p = hit + strlen(mention_token);
        hit = strstr(p, mention_token);
    }

    if (used + 1 < out_sz) {
        size_t rem = strlen(p);
        if (used + rem >= out_sz) rem = out_sz - used - 1;
        memcpy(out + used, p, rem);
        used += rem;
        out[used] = '\0';
    }

    if (used + strlen(T_RESET) + 1 < out_sz) strcat(out, T_RESET);
}

/* ========================== TUI render ========================== */

#define SIDEBAR_W   22  /* width (in cells) of the members sidebar */
#define SIDEBAR_MIN 64  /* only show the sidebar when the terminal is this wide */

static const char *T_NOBOLD = "\033[22m"; /* turn bold off without a full reset */

/* Full-width top bar. We never emit a full reset until the end so the bar
   background color stretches across the whole row via the trailing clear. */
static void tui_draw_top_bar(int cols, int online) {
    (void)cols;
    tui_move_cursor(1, 1);
    tui_write_str(T_BG_BAR);

    char ipbuf[64];
    inet_ntop(AF_INET, &settings.server.sin_addr, ipbuf, sizeof(ipbuf));
    int port = ntohs(settings.server.sin_port);

    char bar[512];
    snprintf(bar, sizeof(bar),
             " %s%smycord%s %s#general%s   %syou %s%s%s   %sserver %s%s:%d%s   %s%s%d online%s   %s%s↑/↓ scroll  Enter send  Ctrl+D quit",
             T_BOLD, T_FG_CYAN, T_NOBOLD,            /* "mycord" */
             T_FG_DIM, T_FG_TEXT,                    /* "#general" */
             T_FG_MUT, T_FG_CYAN, settings.username, /* "you NAME" */
             T_FG_TEXT,
             T_FG_MUT, T_FG_TEXT, ipbuf, port,       /* "server ip:port" */
             T_FG_TEXT,
             T_FG_GRN, "", online,                   /* "N online" */
             T_FG_TEXT,
             T_FG_MUT, T_DIM);                       /* hints */

    tui_write_str(bar);
    tui_write_str(T_CLR_EOL); /* fill the rest of the row with the bar bg */
    tui_write_str(T_RESET);
}

/* Horizontal separator with an optional ┬ where the sidebar divider begins. */
static void tui_draw_separator(int row, int cols, int divider_col) {
    tui_move_cursor(row, 1);
    tui_write_str(T_FG_MUT);
    for (int c = 1; c <= cols; c++) {
        if (divider_col > 0 && c == divider_col) tui_write_str("┬");
        else tui_write_str("─");
    }
    tui_write_str(T_RESET);
}

/* Vertical divider between the chat area and the members sidebar. */
static void tui_draw_divider(int top, int bottom, int col) {
    for (int r = top; r <= bottom; r++) {
        tui_move_cursor(r, col);
        tui_write_str(T_FG_MUT);
        tui_write_str("│");
        tui_write_str(T_RESET);
    }
}

/* Render the members sidebar to the right of the divider. */
static void tui_draw_sidebar(int top, int bottom, int content_col, int avail) {
    if (avail < 4) return;

    pthread_mutex_lock(&users_lock);

    tui_move_cursor(top, content_col);
    char hdr[64];
    snprintf(hdr, sizeof(hdr), "%s%sMEMBERS%s %s%d%s",
             T_BOLD, T_FG_TEXT, T_NOBOLD, T_FG_MUT, users_count, T_RESET);
    tui_write_str(hdr);

    int row = top + 2;
    for (int i = 0; i < users_count && row <= bottom; i++) {
        tui_move_cursor(row, content_col);

        bool me = (strcmp(users[i], settings.username) == 0);
        const char *color = pick_name_color(users[i]);

        /* truncate the name to fit, leaving room for "● " and a "(you)" tag */
        char name[USERNAME_MAX];
        int name_room = avail - 2 - (me ? 6 : 0);
        if (name_room < 3) name_room = 3;
        if (name_room > (int)sizeof(name) - 1) name_room = (int)sizeof(name) - 1;
        snprintf(name, sizeof(name), "%.*s", name_room, users[i]);

        char line[128];
        snprintf(line, sizeof(line), "%s●%s %s%s%s%s%s",
                 T_FG_GRN, T_RESET, color, name, T_RESET,
                 me ? T_FG_MUT : "", me ? " (you)" : "");
        tui_write_str(line);
        tui_write_str(T_RESET);
        row++;
    }

    pthread_mutex_unlock(&users_lock);
}

/* Full-width input bar pinned to the bottom row. */
static void tui_draw_input_bar(int rows, const char *input_buf, int cols) {
    (void)cols;
    tui_move_cursor(rows, 1);
    tui_write_str(T_BG_INP);

    tui_write_str("  ");
    tui_write_str(T_FG_CYAN);
    tui_write_str("›");
    tui_write_str(T_FG_TEXT);
    tui_write_str(" ");

    tui_write_str(input_buf ? input_buf : "");
    tui_write_str(T_CLR_EOL); /* fill the rest of the row with the input bg */
    tui_write_str(T_RESET);
}

/* message area starts at row 3 (after top bar + separator) */
static void tui_render(const char *input_buf) {
    int rows, cols;
    get_term_size(&rows, &cols);

    /* sidebar only when there's room for it */
    bool show_sidebar = cols >= SIDEBAR_MIN;
    int divider_col   = show_sidebar ? (cols - SIDEBAR_W) : 0;
    int msg_width     = show_sidebar ? (divider_col - 2) : (cols - 1);
    if (msg_width < 10) msg_width = 10;

    int header_rows = 2;         /* bar + separator */
    int input_rows  = 1;         /* input bar */
    int msg_top     = header_rows + 1;
    int msg_bottom  = rows - input_rows;
    int msg_rows    = msg_bottom - msg_top + 1;
    if (msg_rows < 1) msg_rows = 1;

    pthread_mutex_lock(&users_lock);
    int online = users_count;
    pthread_mutex_unlock(&users_lock);

    tui_hide_cursor();
    tui_clear_screen();

    tui_draw_top_bar(cols, online);
    tui_draw_separator(2, cols, divider_col);

    pthread_mutex_lock(&history_lock);

    int max_index = history_count - 1;
    int start = max_index - scroll_offset - (msg_rows - 1);
    int end   = max_index - scroll_offset;

    if (end < 0) end = -1;
    if (start < 0) start = 0;

    int line_row = msg_top;
    for (int i = start; i <= end; i++) {
        if (i < 0 || i >= history_count) continue;

        tui_move_cursor(line_row, 1);

        const char *s = history[i];
        if (!s) s = "";

        char tmp[LINE_MAX];
        ansi_trunc(s, tmp, sizeof(tmp), msg_width);

        tui_write_str(tmp);

        line_row++;
        if (line_row > msg_bottom) break;
    }

    pthread_mutex_unlock(&history_lock);

    if (show_sidebar) {
        tui_draw_divider(msg_top, msg_bottom, divider_col);
        tui_draw_sidebar(msg_top, msg_bottom, divider_col + 2, SIDEBAR_W - 2);
    }

    tui_draw_input_bar(rows, input_buf, cols);

    tui_show_cursor();
}

/* ========================== Argument processing ========================== */

static int process_args(int argc, char *argv[]) {
    const char *ip_string = "127.0.0.1";
    const char *domain_string = NULL;
    int port_number = 8080;
    bool saw_ip = false;
    bool saw_domain = false;

    settings.quiet = false;
    settings.tui = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(stdout);
            return 1;
        } else if (strcmp(argv[i], "--quiet") == 0) {
            settings.quiet = true;
        } else if (strcmp(argv[i], "--tui") == 0) {
            settings.tui = true;
        } else if (strcmp(argv[i], "--port") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "Error: --port requires an argument\n");
                return -1;
            }
            char *endptr = NULL;
            long parsed = strtol(argv[i + 1], &endptr, 10);
            if (endptr == argv[i + 1] || *endptr != '\0' ||
                parsed <= 0 || parsed > 65535) {
                fprintf(stderr, "Error: invalid port\n");
                return -1;
            }
            port_number = (int)parsed;
            i++;
        } else if (strcmp(argv[i], "--ip") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "Error: --ip requires an argument\n");
                return -1;
            }
            ip_string = argv[i + 1];
            saw_ip = true;
            i++;
        } else if (strcmp(argv[i], "--domain") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "Error: --domain requires an argument\n");
                return -1;
            }
            domain_string = argv[i + 1];
            saw_domain = true;
            i++;
        } else {
            fprintf(stderr, "Error: unknown argument: %s\n", argv[i]);
            return -1;
        }
    }

    if (saw_ip && saw_domain) {
        fprintf(stderr, "Error: --domain and --ip cannot both be specified\n");
        return -1;
    }

    memset(&settings.server, 0, sizeof(settings.server));
    settings.server.sin_family = AF_INET;
    settings.server.sin_port = htons((uint16_t)port_number);

    if (!saw_domain) {
        if (inet_pton(AF_INET, ip_string, &settings.server.sin_addr) != 1) {
            fprintf(stderr, "Error: invalid IPv4 address\n");
            return -1;
        }
    } else {
        struct hostent *he = gethostbyname(domain_string);
        if (!he || !he->h_addr_list || !he->h_addr_list[0]) {
            fprintf(stderr, "Error: failed to resolve domain\n");
            return -1;
        }
        if (he->h_addrtype != AF_INET) {
            fprintf(stderr, "Error: domain did not resolve to IPv4\n");
            return -1;
        }
        memcpy(&settings.server.sin_addr,
               he->h_addr_list[0],
               sizeof(struct in_addr));
    }

    return 0;
}

/* ========================== Username handling ========================== */

static int get_username(void) {
    memset(settings.username, 0, sizeof(settings.username));

    char temp_buf[128] = {0};
    FILE *pipe = popen("whoami", "r");

    if (pipe != NULL) {
        if (fgets(temp_buf, (int)sizeof(temp_buf), pipe) == NULL) {
            temp_buf[0] = '\0';
        }
        pclose(pipe);
    }

    size_t len = strlen(temp_buf);
    while (len > 0 &&
           (temp_buf[len - 1] == '\n' || temp_buf[len - 1] == '\r')) {
        temp_buf[len - 1] = '\0';
        len--;
    }

    const char *user_str = temp_buf;
    if (user_str[0] == '\0') {
        user_str = getenv("USER");
        if (!user_str) user_str = "";
    }

    len = strlen(user_str);
    if (len == 0 || len >= sizeof(settings.username)) {
        fprintf(stderr, "Error: invalid username\n");
        return -1;
    }

    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)user_str[i];
        if (c >= 128 || !isalnum(c)) {
            fprintf(stderr, "Error: username must be ASCII alphanumeric\n");
            return -1;
        }
    }

    strcpy(settings.username, user_str);
    return 0;
}

/* ========================== Signal handling ========================== */

static void handle_signal(int signo) {
    (void)signo;
    got_signal = 1;
    settings.running = false;
    tui_needs_redraw = 1;
}

/* ========================== Network message helpers ========================== */

static int send_login(void) {
    message_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.type = htonl(MSG_LOGIN);
    strncpy(msg.username, settings.username, sizeof(msg.username) - 1);

    if (perform_full_write(&msg, sizeof(msg)) < 0) {
        fprintf(stderr, "Error: failed to send LOGIN\n");
        return -1;
    }
    return 0;
}

static void send_logout_if_needed(void) {
    if (server_disconnected || settings.socket_fd < 0) return;

    message_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.type = htonl(MSG_LOGOUT);
    (void)perform_full_write(&msg, sizeof(msg));
}

/* ========================== Receive thread ========================== */

static void handle_incoming_message(message_t *incoming) {
    uint32_t msg_type = ntohl(incoming->type);
    uint32_t msg_ts   = ntohl(incoming->timestamp);

    incoming->username[sizeof(incoming->username) - 1] = '\0';
    incoming->message[sizeof(incoming->message) - 1] = '\0';

    if (msg_type == MSG_MESSAGE_RECV) {
        char tbuf[64];
        format_time(msg_ts, tbuf);

        if (!settings.tui) {
            if (settings.quiet) {
                printf("[%s] %s: %s\n", tbuf, incoming->username, incoming->message);
                fflush(stdout);
            } else {
                /* keep your old non-tui formatting (simple) */
                printf("[%s] %s: %s\n", tbuf, incoming->username, incoming->message);
                fflush(stdout);
            }
        } else {
            char line[LINE_MAX];
            build_chat_line(tbuf, incoming->username, incoming->message, line, sizeof(line));
            history_push(line);
        }
    }

    if (msg_type == MSG_SYSTEM) {
        if (!settings.tui) {
            printf("[SYSTEM] %s\n", incoming->message);
            fflush(stdout);
        } else {
            char line[LINE_MAX];
            snprintf(line, sizeof(line), "%s  │ %s%sSYSTEM%s  %s%s%s",
                     T_FG_MUT, T_BOLD, T_FG_BLUE, T_RESET, T_FG_DIM, incoming->message, T_RESET);
            history_push(line);
        }
    }

    if (msg_type == MSG_DISCONNECT) {
        server_disconnected = 1;
        settings.running = false;

        if (!settings.tui) {
            printf("[DISCONNECT] %s\n", incoming->message);
            fflush(stdout);
        } else {
            char line[LINE_MAX];
            snprintf(line, sizeof(line), "%s  │ %s%sDISCONNECT%s  %s%s%s",
                     T_FG_MUT, T_BOLD, T_FG_RED, T_RESET, T_FG_TEXT, incoming->message, T_RESET);
            history_push(line);
        }
    }

    if (msg_type == MSG_USERLIST) {
        /* Sidebar membership update. Only meaningful in TUI mode, but we
           parse it regardless so the data is ready if the UI is shown. */
        users_update_from_csv(incoming->message);
    }

    if (msg_type != MSG_MESSAGE_RECV &&
        msg_type != MSG_SYSTEM &&
        msg_type != MSG_DISCONNECT &&
        msg_type != MSG_USERLIST) {
        if (!settings.tui) {
            fprintf(stderr, "Error: unknown message type %u\n", (unsigned)msg_type);
        } else {
            char line[LINE_MAX];
            snprintf(line, sizeof(line), "%s  │ %s%sError:%s unknown message type %u%s",
                     T_FG_MUT, T_BOLD, T_FG_RED, T_RESET, (unsigned)msg_type, T_RESET);
            history_push(line);
        }
    }
}

static void *receive_messages_thread(void *arg) {
    (void)arg;

    while (settings.running) {
        message_t incoming;
        ssize_t r = perform_full_read(&incoming, sizeof(incoming));

        if (r == 0) {
            settings.running = false;
            if (settings.tui) history_push("  │ \033[1m\033[38;5;75mSYSTEM\033[0m  \033[38;5;245mServer closed connection\033[0m");
            break;
        }
        if (r < 0) {
            if (!settings.running) break;
            settings.running = false;
            if (settings.tui) history_push("  │ \033[1m\033[38;5;203mError:\033[0m \033[38;5;245mfailed to read from server\033[0m");
            else fprintf(stderr, "Error: failed to read from server\n");
            break;
        }

        handle_incoming_message(&incoming);

        if (server_disconnected) break;
    }

    return NULL;
}

/* ========================== TUI input loop ========================== */

static int read_one_byte(unsigned char *out) {
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(STDIN_FILENO, &rfds);

    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 100000; /* 100ms */

    int rc = select(STDIN_FILENO + 1, &rfds, NULL, NULL, &tv);
    if (rc < 0) {
        if (errno == EINTR) return 0;
        return -1;
    }
    if (rc == 0) return 0;
    if (!FD_ISSET(STDIN_FILENO, &rfds)) return 0;

    ssize_t r = read(STDIN_FILENO, out, 1);
    if (r == 1) return 1;
    if (r == 0) return -1;
    if (r < 0 && errno == EINTR) return 0;
    return -1;
}

static void tui_main_loop(void) {
    enable_raw_mode();
    tui_needs_redraw = 1;

    char input[1024];
    size_t in_len = 0;
    input[0] = '\0';

    while (settings.running) {
        if (tui_needs_redraw) {
            tui_needs_redraw = 0;
            tui_render(input);
        }

        unsigned char c = 0;
        int rc = read_one_byte(&c);
        if (rc < 0) {
            settings.running = false;
            break;
        }
        if (rc == 0) continue; /* timeout */

        /* Arrow keys come as ESC [ A/B */
        if (c == 27) {
            unsigned char a = 0, b = 0;
            (void)read_one_byte(&a);
            (void)read_one_byte(&b);

            if (a == '[' && b == 'A') { /* up */
                scroll_offset++;
                pthread_mutex_lock(&history_lock);
                if (history_count > 0 && scroll_offset > history_count - 1) scroll_offset = history_count - 1;
                if (scroll_offset < 0) scroll_offset = 0;
                pthread_mutex_unlock(&history_lock);
                tui_needs_redraw = 1;
            } else if (a == '[' && b == 'B') { /* down */
                scroll_offset--;
                if (scroll_offset < 0) scroll_offset = 0;
                tui_needs_redraw = 1;
            }
            continue;
        }

        /* Ctrl+D => EOF exit */
        if (c == 4) {
            settings.running = false;
            break;
        }

        /* Enter => send message */
        if (c == '\r' || c == '\n') {
            input[in_len] = '\0';

            if (validate_outgoing_message(input, in_len) == 0) {
                message_t out_msg;
                memset(&out_msg, 0, sizeof(out_msg));
                out_msg.type = htonl(MSG_MESSAGE_SEND);
                strncpy(out_msg.message, input, sizeof(out_msg.message) - 1);

                if (perform_full_write(&out_msg, sizeof(out_msg)) < 0) {
                    history_push("  │ \033[1m\033[38;5;203mError:\033[0m \033[38;5;245mfailed to send message\033[0m");
                    settings.running = false;
                    break;
                }
            } else {
                history_push("  │ \033[1m\033[38;5;203mError:\033[0m \033[38;5;245minvalid message\033[0m");
            }

            in_len = 0;
            input[0] = '\0';
            scroll_offset = 0; /* snap back to bottom on send */
            tui_needs_redraw = 1;
            continue;
        }

        /* Backspace */
        if (c == 127 || c == 8) {
            if (in_len > 0) {
                in_len--;
                input[in_len] = '\0';
                tui_needs_redraw = 1;
            }
            continue;
        }

        /* Printable characters */
        if (isprint(c)) {
            if (in_len < sizeof(input) - 1) {
                input[in_len++] = (char)c;
                input[in_len] = '\0';
                tui_needs_redraw = 1;
            }
            continue;
        }
    }

    disable_raw_mode();
}

/* ========================== Main ========================== */

int main(int argc, char *argv[]) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);

    if (sigaction(SIGINT, &sa, NULL) != 0) {
        fprintf(stderr, "Error: %s\n", strerror(errno));
        return 1;
    }
    if (sigaction(SIGTERM, &sa, NULL) != 0) {
        fprintf(stderr, "Error: %s\n", strerror(errno));
        return 1;
    }

    settings.running = true;
    settings.socket_fd = -1;

    int arg_rc = process_args(argc, argv);
    if (arg_rc == 1) return 0;
    if (arg_rc != 0) return 1;

    if (get_username() != 0) return 1;

    settings.socket_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (settings.socket_fd < 0) {
        fprintf(stderr, "Error: %s\n", strerror(errno));
        return 1;
    }

    if (connect(settings.socket_fd,
                (struct sockaddr *)&settings.server,
                sizeof(settings.server)) < 0) {
        fprintf(stderr, "Error: %s\n", strerror(errno));
        close(settings.socket_fd);
        settings.socket_fd = -1;
        return 1;
    }

    if (send_login() != 0) {
        close(settings.socket_fd);
        settings.socket_fd = -1;
        return 1;
    }

    pthread_t recv_thread;
    if (pthread_create(&recv_thread, NULL, receive_messages_thread, NULL) != 0) {
        fprintf(stderr, "Error: failed to start receive thread\n");
        close(settings.socket_fd);
        settings.socket_fd = -1;
        return 1;
    }

    if (!settings.tui) {
        char *line = NULL;
        size_t cap = 0;

        while (settings.running) {
            errno = 0;
            ssize_t nread = getline(&line, &cap, stdin);

            if (nread < 0) {
                if (feof(stdin)) {
                    settings.running = false;
                    break;
                }
                if (errno == EINTR) {
                    if (!settings.running) break;
                    clearerr(stdin);
                    continue;
                }
                fprintf(stderr, "Error: failed to read stdin\n");
                settings.running = false;
                break;
            }

            while (nread > 0 &&
                   (line[(size_t)nread - 1] == '\n' ||
                    line[(size_t)nread - 1] == '\r')) {
                line[(size_t)nread - 1] = '\0';
                nread--;
            }

            if (validate_outgoing_message(line, (size_t)nread) != 0) {
                continue;
            }

            message_t out_msg;
            memset(&out_msg, 0, sizeof(out_msg));
            out_msg.type = htonl(MSG_MESSAGE_SEND);
            strncpy(out_msg.message, line, sizeof(out_msg.message) - 1);

            if (perform_full_write(&out_msg, sizeof(out_msg)) < 0) {
                fprintf(stderr, "Error: failed to send message\n");
                settings.running = false;
                break;
            }
        }

        free(line);
    } else {
        history_push("  │ \033[1m\033[38;5;75mSYSTEM\033[0m  \033[38;5;245mTUI enabled — \033[2m↑/↓ scroll • Enter send • Ctrl+D exit\033[0m");
        tui_main_loop();
    }

    send_logout_if_needed();
    settings.running = false;

    (void)pthread_join(recv_thread, NULL);

    if (settings.tui) {
        tui_show_cursor();
        disable_raw_mode();
        history_free_all();
    }

    if (settings.socket_fd >= 0) {
        close(settings.socket_fd);
        settings.socket_fd = -1;
    }

    return 0;
}
