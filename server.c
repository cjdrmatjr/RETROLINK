/*
 * 레트로 PC통신 서버 (Linux / select)
 * 빌드: gcc server.c -o server
 * 실행: ./server
 * Telnet 2323 / 최신 웹 8080 / IE5 화면 /legacy
 *
 * 읽는 순서: main -> process_clients -> receive_client -> 공통 서비스 함수
 * 수업 코드: 3번 공통 서비스, 7번 socket/bind/listen/accept, 8번 select/recv/send
 * 호환 처리: 4번 Telnet 제어문자, 5번 WebSocket, 6번 HTTP/한글 변환
 * HTTP·WebSocket도 이 파일에서 처리하므로 별도 중계 서버가 필요하지 않다.
 */
#define _POSIX_C_SOURCE 200809L
#include <sys/socket.h>
#include <sys/select.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#include <iconv.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <time.h>
#include <signal.h>
#include <ctype.h>

/* 1. 서버 설정과 사용자별 상태 */
#define MAX_CLIENTS 64
#define LINE_SIZE 8192
#define SEND_SIZE 65536
#define MAX_POSTS 500
#define CHAT_HISTORY 40
#define EVENT_HISTORY 80
#define REQUEST_SIZE 16384

/* 접속 종류와 메뉴 상태는 한 값으로 구분한다. */
typedef enum {
    CONNECTION_NONE,
    CONNECTION_TELNET,
    CONNECTION_HTTP,
    CONNECTION_WEBSOCKET,
    CONNECTION_SESSION
} ConnectionType;

typedef enum { MENU_HOME, MENU_CHAT, MENU_BOARD } MenuState;

typedef enum { TELNET_DATA, TELNET_COMMAND, TELNET_OPTION, TELNET_SUBNEG, TELNET_SUBNEG_COMMAND } TelnetState;

typedef struct {
    /* 공통 접속 정보. IE5 논리 세션은 소켓 없이 fd=-1로 유지한다. */
    int fd;
    unsigned id;
    ConnectionType type;
    MenuState menu_state;
    int observer, close_now, close_after_send;
    char encoding[16], source[16], nickname[49];
    time_t connected_at, last_active, last_ping;

    /* TCP는 메시지 경계가 없으므로 연결마다 입력·송신 버퍼를 둔다. */
    char line[LINE_SIZE], send_buffer[SEND_SIZE];
    size_t line_length, send_length;

    /* Telnet 제어 바이트와 사용자 입력을 구분한다. */
    TelnetState telnet_state;
    int telnet_command, after_cr;

    /* HTTP 요청과 WebSocket 프레임·JSON 응답을 조립한다. */
    unsigned char request_buffer[REQUEST_SIZE];
    size_t request_length;
    char json_buffer[SEND_SIZE];
    size_t json_length;
    int fragmented, head_response;
    unsigned session_user;

    /* IE5 쿠키 세션과 폼 오류 메시지. */
    char token[65], csrf[65], last_error[256];
} Client;

typedef struct {
    unsigned id;
    long long at;
    char nickname[49], title[181], body[1801];
} Post;

typedef struct {
    unsigned seq;
    long long at;
    char nickname[49], text[901];
} Message;

static Client clients[MAX_CLIENTS];
static Post posts[MAX_POSTS];
static int post_count;
static Message history[CHAT_HISTORY];
static unsigned message_seq;
static unsigned next_id = 1;
static unsigned long event_seq;

typedef struct {
    char json[1024], kind[20];
    size_t bytes;
} Event;

static Event events[EVENT_HISTORY];
static const char *bind_address = "0.0.0.0";
static int telnet_port = 2323, http_port = 8080;
static const char *board_path = "board.tsv";
static const char *web_root = "web";
static int session_ttl = 900;
static const char *default_encoding = "cp949";
static volatile sig_atomic_t running = 1;

/* 2. 공통 문자열 처리와 송신 버퍼 */
static int client_in_use(const Client *c) { return c->fd >= 0 || c->type == CONNECTION_SESSION; }

static long long current_millis(void) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void stop_server(int sig) {
    (void)sig;
    running = 0;
}

static int retryable_error(void) { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR; }

static int set_nonblocking(int fd) { return fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK); }

/* Escape JSON independently of transport; valid UTF-8 is preserved. */
static void escape_json(char *dst, size_t cap, const char *src) {
    size_t n = 0;
    for (; *src && n + 7 < cap; src++) {
        unsigned char c = (unsigned char)*src;
        if (c == '"' || c == '\\') {
            dst[n++] = '\\';
            dst[n++] = (char)c;
        } else if (c < 32) {
            n += (size_t)snprintf(dst + n, cap - n, "\\u%04x", c);
        } else
            dst[n++] = (char)c;
    }
    dst[n] = 0;
}

static int valid_utf8(const unsigned char *p, size_t len) {
    size_t i = 0;
    while (i < len) {
        uint32_t v;
        int n, j;
        unsigned char first = p[i++];
        if (first < 128) continue;
        if (first >= 0xc2 && first <= 0xdf) {
            v = first & 31;
            n = 1;
        } else if (first >= 0xe0 && first <= 0xef) {
            v = first & 15;
            n = 2;
        } else if (first >= 0xf0 && first <= 0xf4) {
            v = first & 7;
            n = 3;
        } else
            return 0;
        for (j = 0; j < n; j++) {
            if (i >= len || (p[i] & 0xc0) != 0x80) return 0;
            v = (v << 6) | (p[i++] & 63);
        }
        if ((n == 2 && v < 0x800) || (n == 3 && v < 0x10000) || v > 0x10ffff || (v >= 0xd800 && v <= 0xdfff)) return 0;
    }
    return 1;
}

static int valid_text(const char *text) {
    const unsigned char *p = (const unsigned char *)text;
    if (!valid_utf8(p, strlen(text))) return 0;
    for (; *p; p++)
        if (*p < 32 || *p == 127) return 0;
    return 1;
}

static int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    c = (char)tolower((unsigned char)c);
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

/* 빈 필드도 유지한다. 너무 많은 필드는 -1로 거부한다. */
static int split_fields(char *text, char **fields, int capacity) {
    int count = 1;
    fields[0] = text;
    for (char *p = text; *p; p++)
        if (*p == '\t') {
            if (count == capacity) return -1;
            *p = 0;
            fields[count++] = p + 1;
        }
    return count;
}

static int decode_field(char *s, int form) {
    char *d = s;
    while (*s) {
        if (*s == '%') {
            int a, b;
            if (!s[1] || !s[2] || (a = hex_value(s[1])) < 0 || (b = hex_value(s[2])) < 0) return 0;
            *d = (char)(a * 16 + b);
            if (!*d) return 0;
            d++;
            s += 3;
        } else {
            *d++ = (form && *s == '+') ? ' ' : *s;
            s++;
        }
    }
    *d = 0;
    return 1; /* UTF-8 is validated by the caller from the original start. */
}

static void encode_field(char *dst, size_t cap, const char *s) {
    static const char h[] = "0123456789ABCDEF";
    size_t n = 0;
    while (*s && n + 4 < cap) {
        unsigned char c = (unsigned char)*s++;
        if (isalnum(c) && c < 128)
            dst[n++] = (char)c;
        else {
            dst[n++] = '%';
            dst[n++] = h[c >> 4];
            dst[n++] = h[c & 15];
        }
    }
    dst[n] = 0;
}

static void queue_bytes(Client *c, const char *s, size_t n) {
    if (c->close_now) return;
    if (n > SEND_SIZE - c->send_length) {
        c->close_now = 1;
        return;
    }
    memcpy(c->send_buffer + c->send_length, s, n);
    c->send_length += n;
}

static void send_websocket_frame(Client *c, unsigned opcode, const unsigned char *data, size_t n) {
    unsigned char h[10];
    size_t hn = 2, i;
    h[0] = (unsigned char)(0x80 | opcode);
    if (n < 126)
        h[1] = (unsigned char)n;
    else if (n < 65536) {
        h[1] = 126;
        h[2] = (unsigned char)(n >> 8);
        h[3] = (unsigned char)n;
        hn = 4;
    } else {
        h[1] = 127;
        for (i = 0; i < 8; i++) h[2 + i] = (unsigned char)((uint64_t)n >> (56 - 8 * i));
        hn = 10;
    }
    if (hn + n > SEND_SIZE - c->send_length) {
        c->close_now = 1;
        return;
    }
    queue_bytes(c, (char *)h, hn);
    queue_bytes(c, (const char *)data, n);
}

static void queue_json(Client *c, const char *s, size_t n) {
    size_t i;
    if (c->type == CONNECTION_SESSION) return;
    for (i = 0; i < n; i++) {
        if (s[i] == '\n') {
            send_websocket_frame(c, 1, (unsigned char *)c->json_buffer, c->json_length);
            c->json_length = 0;
        } else if (c->json_length < SEND_SIZE - 1)
            c->json_buffer[c->json_length++] = s[i];
        else {
            c->close_now = 1;
            return;
        }
    }
}

/* Convert only at the terminal boundary; the service and disk use UTF-8. */
static int convert_encoding(const char *from, const char *to, const char *src, char *dst, size_t cap) {
    if (!strcmp(from, to)) {
        if (strlen(src) >= cap) return 0;
        strcpy(dst, src);
        return 1;
    }
    iconv_t cd = iconv_open(to, from);
    size_t il = strlen(src), ol = cap - 1;
    char *ip = (char *)src, *op = dst;
    if (cd == (iconv_t)-1) return 0;
    if (iconv(cd, &ip, &il, &op, &ol) == (size_t)-1) {
        iconv_close(cd);
        return 0;
    }
    *op = 0;
    iconv_close(cd);
    return 1;
}

static void send_terminal(Client *c, const char *s) {
    char converted[SEND_SIZE];
    if (!convert_encoding("utf-8", c->encoding, s, converted, sizeof(converted)))
        strcpy(converted, "[encoding: unrepresentable character]\r\n");
    queue_bytes(c, converted, strlen(converted));
}

static void terminal_printf(Client *c, const char *format, ...) {
    char text[SEND_SIZE];
    va_list args;
    va_start(args, format);
    int n = vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    if (n < 0 || (size_t)n >= sizeof(text))
        c->close_now = 1;
    else
        send_terminal(c, text);
}

static void send_json(Client *c, const char *fmt, ...) {
    char b[SEND_SIZE];
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof(b)) {
        c->close_now = 1;
        return;
    }
    queue_json(c, b, (size_t)n);
}

/* 3. 실제 통신 이벤트와 공통 서비스 */
static void record_event(Client *c, const char *kind, size_t bytes, const char *reason) {
    char b[1024], safe[160];
    int n, i;
    if (c && c->observer) return; /* No recursive observation of observer traffic. */
    escape_json(safe, sizeof(safe), reason ? reason : "");
    n = snprintf(b, sizeof(b),
                 "{\"type\":\"event\",\"seq\":%lu,\"time\":%lld,\"kind\":\"%s\",\"client\":%u,\"source\":\"%"
                 "s\",\"session\":%u,\"bytes\":%zu,\"detail\":\"%s\"}\n",
                 ++event_seq, current_millis(), kind, c ? c->id : 0, c ? c->source : "server", c ? c->session_user : 0,
                 bytes, safe);
    {
        Event *e = &events[(event_seq - 1) % EVENT_HISTORY];
        strcpy(e->json, b);
        strcpy(e->kind, kind);
        e->bytes = bytes;
    }
    fputs(b, stdout);
    fflush(stdout);
    for (i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].fd >= 0 && clients[i].observer) queue_json(&clients[i], b, (size_t)n);
}

static void send_error(Client *c, const char *s) {
    char safe[512];
    escape_json(safe, sizeof(safe), s);
    snprintf(c->last_error, sizeof(c->last_error), "%s", s);
    if (c->type == CONNECTION_TELNET) {
        terminal_printf(c, "%s\r\n> ", s);
    } else
        send_json(c, "{\"type\":\"error\",\"message\":\"%s\"}\n", safe);
}

static void show_menu(Client *c) {
    send_terminal(c, "\r\n+--------------------------------------------+\r\n"
                     "| RETRO LINK / 레트로 PC통신                  |\r\n"
                     "+--------------------------------------------+\r\n"
                     "  1. 공용 대화방 / Chat\r\n  2. 접속자 / Users\r\n  3. 게시판 / Board\r\n  0. 종료 / Quit\r\n"
                     " /menu /who /list /read ID /post TITLE|BODY\r\n /encoding utf-8|cp949|euc-kr\r\n선택 > ");
}

static void send_users(Client *c) {
    int i, first = 1;
    char nickname[300];
    if (c->type == CONNECTION_TELNET)
        send_terminal(c, "\r\n[접속자 / Users]\r\n");
    else
        send_json(c, "{\"type\":\"users\",\"users\":[");
    for (i = 0; i < MAX_CLIENTS; i++)
        if (client_in_use(&clients[i]) && clients[i].nickname[0] && !clients[i].close_now) {
            Client *u = &clients[i];
            escape_json(nickname, sizeof(nickname), u->nickname);
            if (c->type == CONNECTION_TELNET) {
                terminal_printf(c, "%s\r\n", u->nickname);
            } else {
                send_json(c, "%s{\"id\":%u,\"nick\":\"%s\",\"source\":\"%s\"}", first ? "" : ",", u->id, nickname,
                          u->source);
                first = 0;
            }
        }
    if (c->type == CONNECTION_TELNET)
        send_terminal(c, "> ");
    else
        send_json(c, "]}\n");
}

static void broadcast_users(void) {
    int i;
    for (i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].fd >= 0 && clients[i].nickname[0] && clients[i].type != CONNECTION_TELNET &&
            !clients[i].close_now)
            send_users(&clients[i]);
}

static void send_chat(Client *c, Message *m) {
    char nickname[300], text[5500];
    escape_json(nickname, sizeof(nickname), m->nickname);
    escape_json(text, sizeof(text), m->text);
    send_json(c, "{\"type\":\"chat\",\"seq\":%u,\"time\":%lld,\"nick\":\"%s\",\"text\":\"%s\"}\n", m->seq, m->at,
              nickname, text);
}

static void send_message(Client *c, const char *text) {
    Message *m;
    int i;
    if (!*text || strlen(text) > 900 || !valid_text(text)) {
        send_error(c, "Message must be 1..900 UTF-8 bytes; no control characters.");
        return;
    }
    m = &history[message_seq % CHAT_HISTORY];
    memset(m, 0, sizeof(*m));
    m->seq = ++message_seq;
    m->at = current_millis();
    strcpy(m->nickname, c->nickname);
    strcpy(m->text, text);
    for (i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].fd >= 0 && clients[i].nickname[0] && !clients[i].close_now) {
            Client *d = &clients[i];
            if (d->type == CONNECTION_TELNET) {
                terminal_printf(d, "\r\n[%s] %s\r\n> ", m->nickname, text);
            } else
                send_chat(d, m);
        }
    if (c->type != CONNECTION_TELNET) send_json(c, "{\"type\":\"ok\",\"command\":\"SAY\"}\n");
}

static void send_post_list(Client *c) {
    int i, first = 1;
    char title[1200], nickname[300];
    if (c->type == CONNECTION_TELNET)
        send_terminal(c, "\r\n[게시판 / Board] /read ID /post TITLE|BODY\r\n");
    else
        send_json(c, "{\"type\":\"posts\",\"posts\":[");
    for (i = post_count - 1; i >= 0 && i >= post_count - 50; i--) {
        Post *p = &posts[i];
        if (c->type == CONNECTION_TELNET) {
            terminal_printf(c, "%u %s / %s\r\n", p->id, p->title, p->nickname);
        } else {
            escape_json(title, sizeof(title), p->title);
            escape_json(nickname, sizeof(nickname), p->nickname);
            send_json(c, "%s{\"id\":%u,\"time\":%lld,\"title\":\"%s\",\"nick\":\"%s\"}", first ? "" : ",", p->id, p->at,
                      title, nickname);
            first = 0;
        }
    }
    if (c->type == CONNECTION_TELNET)
        send_terminal(c, "> ");
    else
        send_json(c, "]}\n");
}

static Post *find_post(const char *number) {
    char *end;
    unsigned long id = strtoul(number, &end, 10);
    if (!*number || *end || !id) return NULL;
    for (int i = 0; i < post_count; i++)
        if (posts[i].id == id) return &posts[i];
    return NULL;
}

static void send_post(Client *c, const char *number) {
    Post *p = find_post(number);
    char title[1200], nickname[300], body[11000];
    if (!p) {
        send_error(c, "Post not found.");
        return;
    }
    if (c->type == CONNECTION_TELNET) {
        terminal_printf(c, "\r\n%s / %s\r\n----------------------------------------\r\n%s\r\n> ", p->title, p->nickname,
                        p->body);
    } else {
        escape_json(title, sizeof(title), p->title);
        escape_json(nickname, sizeof(nickname), p->nickname);
        escape_json(body, sizeof(body), p->body);
        send_json(c, "{\"type\":\"post\",\"id\":%u,\"time\":%lld,\"title\":\"%s\",\"nick\":\"%s\",\"body\":\"%s\"}\n",
                  p->id, p->at, title, nickname, body);
    }
}

static int append_post(Post *p) {
    char a[160], b[560], d[5500];
    FILE *f;
    int ok;
    encode_field(a, sizeof(a), p->nickname);
    encode_field(b, sizeof(b), p->title);
    encode_field(d, sizeof(d), p->body);
    f = fopen(board_path, "ab");
    if (!f) return 0;
    ok = fprintf(f, "%u\t%lld\t%s\t%s\t%s\n", p->id, p->at, a, b, d) > 0;
    if (fflush(f) != 0) ok = 0;
    if (fclose(f) != 0) ok = 0;
    return ok;
}

static void write_post(Client *c, const char *title, const char *body) {
    Post p;
    int i;
    if (post_count >= MAX_POSTS) {
        send_error(c, "Board is full (500 posts).");
        return;
    }
    if (!*title || strlen(title) > 180 || !valid_text(title) || !*body || strlen(body) > 1800 || !valid_text(body)) {
        send_error(c, "Title: 1..180 bytes; body: 1..1800 bytes; no control characters.");
        return;
    }
    memset(&p, 0, sizeof(p));
    p.id = post_count ? posts[post_count - 1].id + 1 : 1;
    p.at = current_millis();
    strcpy(p.nickname, c->nickname);
    strcpy(p.title, title);
    strcpy(p.body, body);
    if (!append_post(&p)) {
        send_error(c, "Cannot save board file.");
        return;
    }
    posts[post_count++] = p;
    record_event(c, "store", strlen(body), "board append");
    if (c->type == CONNECTION_TELNET)
        send_terminal(c, "게시글 저장 완료 / Saved\r\n> ");
    else
        send_json(c, "{\"type\":\"saved\",\"id\":%u}\n", p.id);
    for (i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].fd >= 0 && clients[i].nickname[0] && clients[i].type != CONNECTION_TELNET)
            send_post_list(&clients[i]);
}

static void login_client(Client *c, const char *nickname, const char *source) {
    int i;
    char safe[300];
    if (c->nickname[0]) {
        send_error(c, "Already logged in.");
        return;
    }
    if (!*nickname || strlen(nickname) > 48 || !valid_text(nickname) || strchr(nickname, ' ') ||
        strchr(nickname, '|')) {
        send_error(c, "Nickname: 1..48 UTF-8 bytes, without spaces or |.");
        return;
    }
    for (i = 0; i < MAX_CLIENTS; i++)
        if (client_in_use(&clients[i]) && !strcmp(clients[i].nickname, nickname)) {
            send_error(c, "Nickname already in use.");
            return;
        }
    strcpy(c->nickname, nickname);
    if (c->type != CONNECTION_TELNET) strcpy(c->source, !strcmp(source, "ie5") ? "ie5" : "web");
    escape_json(safe, sizeof(safe), nickname);
    record_event(c, "login", 0, "nickname accepted");
    if (c->type == CONNECTION_TELNET)
        show_menu(c);
    else
        send_json(c, "{\"type\":\"ready\",\"id\":%u,\"nick\":\"%s\"}\n", c->id, safe);
    broadcast_users();
}

/* 4. Telnet 메뉴와 입력 처리 */
static void handle_terminal_line(Client *c, char *line) {
    /* 번호 메뉴를 문자 명령으로 바꾸면 같은 처리 경로를 사용할 수 있다. */
    if (c->nickname[0] && c->menu_state == MENU_HOME) {
        if (!strcmp(line, "0"))
            line = "/quit";
        else if (!strcmp(line, "1"))
            line = "/chat";
        else if (!strcmp(line, "2"))
            line = "/who";
        else if (!strcmp(line, "3"))
            line = "/list";
    }
    if (!strncmp(line, "/encoding ", 10)) {
        const char *name = line + 10;
        if (strcmp(name, "utf-8") && strcmp(name, "cp949") && strcmp(name, "euc-kr"))
            send_error(c, "Use utf-8, cp949 or euc-kr.");
        else {
            strcpy(c->encoding, name);
            send_terminal(c, "Encoding set. Nickname or command > ");
        }
    } else if (!c->nickname[0])
        login_client(c, line, "telnet");
    else if (!strcmp(line, "/quit")) {
        send_terminal(c, "Goodbye.\r\n");
        c->close_after_send = 1;
    } else if (!strcmp(line, "/menu")) {
        c->menu_state = MENU_HOME;
        show_menu(c);
    } else if (!strcmp(line, "/chat")) {
        c->menu_state = MENU_CHAT;
        send_terminal(c, "\r\n[공용 대화방 / Chat] /menu to return\r\n> ");
    } else if (!strcmp(line, "/who"))
        send_users(c);
    else if (!strcmp(line, "/list")) {
        c->menu_state = MENU_BOARD;
        send_post_list(c);
    } else if (!strncmp(line, "/read ", 6))
        send_post(c, line + 6);
    else if (!strncmp(line, "/post ", 6)) {
        char *body = strchr(line + 6, '|');
        if (!body)
            send_error(c, "/post TITLE|BODY");
        else {
            *body++ = 0;
            write_post(c, line + 6, body);
        }
    } else if (!strncmp(line, "/say ", 5))
        send_message(c, line + 5);
    else if (c->menu_state == MENU_CHAT && line[0] != '/')
        send_message(c, line);
    else
        send_error(c, "Choose 1, 2, 3, 0 or /menu.");
}

static void send_history(Client *c) {
    unsigned start = message_seq > CHAT_HISTORY ? message_seq - CHAT_HISTORY : 0;
    for (unsigned i = start; i < message_seq; i++) send_chat(c, &history[i % CHAT_HISTORY]);
    send_json(c, "{\"type\":\"history_end\"}\n");
}

static void handle_web_command(Client *c, char *line) {
    char *args[4];
    int i, n = split_fields(line, args, 4);
    if (n < 0) {
        send_error(c, "Too many fields.");
        return;
    }
    for (i = 1; i < n; i++) { /* unquote is in-place; validate from the original start. */
        if (!decode_field(args[i], 0) || !valid_text(args[i])) {
            send_error(c, "Invalid UTF-8 or percent encoding.");
            return;
        }
    }
    if (!strcmp(args[0], "QUIT") && n == 1) {
        send_json(c, "{\"type\":\"bye\"}\n");
        c->close_after_send = 1;
        return;
    }
    if (!strcmp(args[0], "HELLO") && n == 3) {
        login_client(c, args[1], args[2]);
        return;
    }
    if (!c->nickname[0]) {
        send_error(c, "HELLO required.");
        return;
    }
    if (!strcmp(args[0], "SAY") && n == 2)
        send_message(c, args[1]);
    else if (!strcmp(args[0], "WHO") && n == 1)
        send_users(c);
    else if (!strcmp(args[0], "LIST") && n == 1)
        send_post_list(c);
    else if (!strcmp(args[0], "READ") && n == 2)
        send_post(c, args[1]);
    else if (!strcmp(args[0], "POST") && n == 3)
        write_post(c, args[1], args[2]);
    else if (!strcmp(args[0], "HISTORY") && n == 1) {
        send_history(c);
    } else
        send_error(c, "Unknown command or invalid fields.");
}

/* Scan character boundaries: CP949 trailing bytes may themselves be ASCII. */
static void erase_last_character(Client *c) {
    size_t pos = 0, last = 0;
    while (pos < c->line_length) {
        unsigned char ch = (unsigned char)c->line[pos];
        size_t width = 1;
        last = pos;
        if (!strcmp(c->encoding, "utf-8")) {
            if (ch >= 0xc2 && ch <= 0xdf)
                width = 2;
            else if (ch >= 0xe0 && ch <= 0xef)
                width = 3;
            else if (ch >= 0xf0 && ch <= 0xf4)
                width = 4;
        } else if (ch >= 0x81 && ch <= 0xfe)
            width = 2;
        pos += width;
    }
    c->line_length = last;
}

static void handle_terminal_byte(Client *c, unsigned char ch) {

    if (c->telnet_state == TELNET_COMMAND) {
        if (ch == 255) {
            c->telnet_state = TELNET_DATA;
        } /* escaped IAC becomes data */
        else if (ch >= 251 && ch <= 254) {
            c->telnet_command = ch;
            c->telnet_state = TELNET_OPTION;
            return;
        } else {
            c->telnet_state = ch == 250 ? TELNET_SUBNEG : TELNET_DATA;
            return;
        }
    } else if (c->telnet_state == TELNET_OPTION) {
        if (c->telnet_command == 251 || c->telnet_command == 253) {
            unsigned char reply[3] = {255, (unsigned char)(c->telnet_command == 251 ? 254 : 252), ch};
            queue_bytes(c, (char *)reply, 3);
        }
        c->telnet_state = TELNET_DATA;
        return;
    } else if (c->telnet_state == TELNET_SUBNEG) {
        if (ch == 255) c->telnet_state = TELNET_SUBNEG_COMMAND;
        return;
    } else if (c->telnet_state == TELNET_SUBNEG_COMMAND) {
        c->telnet_state = ch == 240 ? TELNET_DATA : TELNET_SUBNEG;
        return;
    } else if (ch == 255) {
        c->telnet_state = TELNET_COMMAND;
        return;
    }

    if (c->after_cr) {
        c->after_cr = 0;
        if (ch == '\n' || ch == 0) return;
    }
    if (ch == '\r' || ch == '\n') {
        char line[LINE_SIZE];
        c->line[c->line_length] = 0;
        c->after_cr = ch == '\r';
        if (c->line_length) {
            if (convert_encoding(c->encoding, "utf-8", c->line, line, sizeof(line)))
                handle_terminal_line(c, line);
            else
                send_error(c, "Invalid input encoding; try /encoding cp949 or utf-8.");
        }
        c->line_length = 0;
        return;
    }
    if (ch == 8 || ch == 127) {
        if (c->line_length) erase_last_character(c);
        return;
    }
    if (ch == 0 || (ch < 32 && ch != '\t')) {
        send_error(c, "Control character rejected.");
        c->close_now = 1;
        return;
    }
    if (c->line_length >= LINE_SIZE - 1) {
        c->close_now = 1;
        return;
    } /* discard whole oversized connection, never execute a truncated command */
    c->line[c->line_length++] = (char)ch;
}

/* WebSocket handshake uses SHA-1 only as specified in RFC 6455, not for login. */
/* 5. WebSocket 연결 협상과 프레임 처리 */
static uint32_t rol32(uint32_t x, unsigned n) { return (x << n) | (x >> (32 - n)); }

static void sha1_digest(const unsigned char *data, size_t len, unsigned char digest[20]) {
    unsigned char blocks[256];
    uint32_t h[5] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0};
    size_t total = ((len + 9 + 63) / 64) * 64, off;
    unsigned i;
    memset(blocks, 0, sizeof(blocks));
    memcpy(blocks, data, len);
    blocks[len] = 0x80;
    for (i = 0; i < 8; i++) blocks[total - 1 - i] = (unsigned char)(((uint64_t)len * 8) >> (8 * i));
    for (off = 0; off < total; off += 64) {
        uint32_t w[80], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (i = 0; i < 16; i++)
            w[i] = ((uint32_t)blocks[off + 4 * i] << 24) | ((uint32_t)blocks[off + 4 * i + 1] << 16) |
                   ((uint32_t)blocks[off + 4 * i + 2] << 8) | blocks[off + 4 * i + 3];
        for (i = 16; i < 80; i++) w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        for (i = 0; i < 80; i++) {
            uint32_t f, k, t;
            if (i < 20) {
                f = (b & c) | ((~b) & d);
                k = 0x5a827999;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ed9eba1;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8f1bbcdc;
            } else {
                f = b ^ c ^ d;
                k = 0xca62c1d6;
            }
            t = rol32(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = rol32(b, 30);
            b = a;
            a = t;
        }
        h[0] += a;
        h[1] += b;
        h[2] += c;
        h[3] += d;
        h[4] += e;
    }
    for (i = 0; i < 20; i++) digest[i] = (unsigned char)(h[i / 4] >> (24 - 8 * (i % 4)));
}

static void base64_encode(const unsigned char *data, size_t n, char *out) {
    static const char abc[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t i, k = 0;
    for (i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)data[i] << 16;
        if (i + 1 < n) v |= (uint32_t)data[i + 1] << 8;
        if (i + 2 < n) v |= data[i + 2];
        out[k++] = abc[v >> 18];
        out[k++] = abc[(v >> 12) & 63];
        out[k++] = i + 1 < n ? abc[(v >> 6) & 63] : '=';
        out[k++] = i + 2 < n ? abc[v & 63] : '=';
    }
    out[k] = 0;
}

static int ascii_equal(const char *a, const char *b) { return strcasecmp(a, b) == 0; }

static int has_token(const char *value, const char *token) {
    char copy[256], *p, *next;
    snprintf(copy, sizeof(copy), "%s", value);
    p = copy;
    while (*p) {
        char *end;
        next = strchr(p, ',');
        if (next) *next++ = 0;
        while (*p == ' ' || *p == '\t') p++;
        end = p + strlen(p);
        while (end > p && (end[-1] == ' ' || end[-1] == '\t')) *--end = 0;
        if (ascii_equal(p, token)) return 1;
        if (!next) break;
        p = next;
    }
    return 0;
}

static int random_token(char token[65]) {
    unsigned char data[32];
    size_t i;
    FILE *f = fopen("/dev/urandom", "rb");
    size_t n;
    if (!f) return 0;
    n = fread(data, 1, sizeof(data), f);
    fclose(f);
    if (n != sizeof(data)) return 0;
    for (i = 0; i < 32; i++) snprintf(token + i * 2, 3, "%02x", data[i]);
    return 1;
}

static void close_websocket(Client *c, unsigned code) {
    unsigned char data[2] = {(unsigned char)(code >> 8), (unsigned char)code};
    if (!c->close_after_send) send_websocket_frame(c, 8, data, 2);
    c->close_after_send = 1;
}

static void send_initial_state(Client *c) {
    send_history(c);
    send_users(c);
    send_post_list(c);
}

static void handle_websocket_command(Client *c) {
    size_t i;
    int was_logged = c->nickname[0] != 0;
    if (!valid_utf8((unsigned char *)c->line, c->line_length)) {
        close_websocket(c, 1007);
        return;
    }
    for (i = 0; i < c->line_length; i++)
        if ((unsigned char)c->line[i] < 32 && c->line[i] != '\t') {
            close_websocket(c, 1008);
            return;
        }
    c->line[c->line_length] = 0;
    if (c->observer) {
        send_error(c, "Observation socket is read-only.");
        return;
    }
    if (!strncmp(c->line, "OBSERVE", 7)) {
        send_error(c, "Use the /events endpoint.");
        return;
    }
    handle_web_command(c, c->line);
    if (!was_logged && c->nickname[0]) send_initial_state(c);
}

static void handle_websocket_frames(Client *c) {
    while (c->request_length >= 2 && !c->close_now && !c->close_after_send) {
        unsigned char *p = c->request_buffer;
        unsigned op = p[0] & 15;
        int fin = (p[0] & 128) != 0;
        uint64_t length = p[1] & 127;
        size_t offset = 2, n, i;
        unsigned char mask[4], payload[LINE_SIZE];
        if ((p[0] & 0x70) || !(p[1] & 128)) {
            close_websocket(c, 1002);
            return;
        }
        if (length == 126) {
            if (c->request_length < 4) return;
            length = ((unsigned)p[2] << 8) | p[3];
            offset = 4;
            if (length < 126) {
                close_websocket(c, 1002);
                return;
            }
        } else if (length == 127) {
            if (c->request_length < 10) return;
            if (p[2] & 128) {
                close_websocket(c, 1002);
                return;
            }
            length = 0;
            for (i = 2; i < 10; i++) length = (length << 8) | p[i];
            offset = 10;
            if (length < 65536) {
                close_websocket(c, 1002);
                return;
            }
        }
        if (op >= 8 && (!fin || length > 125)) {
            close_websocket(c, 1002);
            return;
        }
        if (length >= LINE_SIZE) {
            close_websocket(c, 1009);
            return;
        }
        n = (size_t)length;
        if (c->request_length < offset + 4 + n) return;
        memcpy(mask, p + offset, 4);
        offset += 4;
        for (i = 0; i < n; i++) payload[i] = p[offset + i] ^ mask[i % 4];
        c->request_length -= offset + n;
        memmove(c->request_buffer, c->request_buffer + offset + n, c->request_length);
        if (op == 8) {
            unsigned code = n >= 2 ? ((unsigned)payload[0] << 8) | payload[1] : 1000;
            if (n == 1 || (n >= 2 && !((code >= 1000 && code <= 1014 && code != 1004 && code != 1005 && code != 1006) ||
                                       (code >= 3000 && code <= 4999)))) {
                close_websocket(c, 1002);
                return;
            }
            if (n > 2 && !valid_utf8(payload + 2, n - 2)) {
                close_websocket(c, 1007);
                return;
            }
            send_websocket_frame(c, 8, payload, n);
            c->close_after_send = 1;
            return;
        }
        if (op == 9) {
            send_websocket_frame(c, 10, payload, n);
            continue;
        }
        if (op == 10) continue;
        if (op == 2) {
            close_websocket(c, 1003);
            return;
        }
        if ((op != 0 && op != 1) || (op == 0 && !c->fragmented) || (op == 1 && c->fragmented)) {
            close_websocket(c, 1002);
            return;
        }
        if (op == 1) c->line_length = 0;
        if (n >= LINE_SIZE - c->line_length) {
            close_websocket(c, 1009);
            return;
        }
        memcpy(c->line + c->line_length, payload, n);
        c->line_length += n;
        c->fragmented = !fin;
        if (fin) {
            handle_websocket_command(c);
            c->line_length = 0;
        }
    }
}

/* 6. HTTP 요청과 IE5용 HTML 화면 */
typedef struct {
    char data[49152];
    size_t len;
    int failed;
} Text;

typedef struct {
    char method[8], target[2048], version[16], host[256], origin[512], upgrade[64], connection[256];
    char wskey[64], wsversion[16], cookie[2048], content_type[128];
    size_t length;
    int has_length;
} Http;

static void append_html(Text *t, const char *fmt, ...) {
    va_list ap;
    int n;
    if (t->failed) return;
    va_start(ap, fmt);
    n = vsnprintf(t->data + t->len, sizeof(t->data) - t->len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof(t->data) - t->len)
        t->failed = 1;
    else
        t->len += (size_t)n;
}

static void escape_html(Text *t, const char *text) {
    const char *characters = "&<>\"'";
    const char *entities[] = {"&amp;", "&lt;", "&gt;", "&quot;", "&#39;"};
    for (; *text && !t->failed; text++) {
        const char *match = strchr(characters, *text);
        if (match)
            append_html(t, "%s", entities[match - characters]);
        else
            append_html(t, "%c", *text);
    }
}

static void html_value(Text *page, const char *before, const char *value, const char *after) {
    append_html(page, "%s", before);
    escape_html(page, value);
    append_html(page, "%s", after);
}

static void send_http(Client *c, int status, const char *type, const char *body, size_t n, const char *extra,
                      int head) {
    char header[1536];
    int k;
    const char *reason = "Error";

    /* HTTP 상태 번호와 설명의 대응표 */
    const struct {
        int status;
        const char *text;
    } reasons[] = {{200, "OK"},
                   {302, "Found"},
                   {400, "Bad Request"},
                   {403, "Forbidden"},
                   {404, "Not Found"},
                   {405, "Method Not Allowed"},
                   {411, "Length Required"},
                   {413, "Payload Too Large"},
                   {431, "Request Header Fields Too Large"},
                   {500, "Internal Server Error"},
                   {501, "Not Implemented"},
                   {503, "Service Unavailable"}};

    for (size_t i = 0; i < sizeof(reasons) / sizeof(reasons[0]); i++)
        if (reasons[i].status == status) reason = reasons[i].text;
    head = head || c->head_response;
    k = snprintf(header, sizeof(header),
                 "HTTP/1.0 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: "
                 "close\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n%s\r\n",
                 status, reason, type, n, extra ? extra : "");
    if (k < 0 || (size_t)k >= sizeof(header) || (size_t)k + (head ? 0 : n) > SEND_SIZE - c->send_length) {
        c->close_now = 1;
        return;
    }
    queue_bytes(c, header, (size_t)k);
    if (!head) queue_bytes(c, body, n);
    c->close_after_send = 1;
}

static void send_http_error(Client *c, int status, const char *message) {
    send_http(c, status, "text/plain; charset=utf-8", message, strlen(message), NULL, 0);
}

static const char *encoding_name(const char *s) {
    if (!strcmp(s, "utf-8") || !strcmp(s, "euc-kr") || !strcmp(s, "cp949")) return s;
    return "cp949";
}

/* Decode URL-encoded fields using the charset selected by the legacy session. */
static int read_form_field(const char *form, const char *key, const char *encoding, char *out, size_t cap,
                           int paragraph) {
    const char *p = form;
    size_t key_len = strlen(key);
    char bytes[LINE_SIZE], converted[LINE_SIZE];
    out[0] = 0;
    while (*p) {
        const char *end = strchr(p, '&'), *equal;
        size_t n, i;
        if (!end) end = p + strlen(p);
        equal = memchr(p, '=', (size_t)(end - p));
        if (equal && (size_t)(equal - p) == key_len && !memcmp(p, key, key_len)) {
            p = equal + 1;
            n = (size_t)(end - p);
            if (n >= sizeof(bytes)) return 0;
            memcpy(bytes, p, n);
            bytes[n] = 0;
            if (!decode_field(bytes, 1)) return 0;
            if (!convert_encoding(encoding, "utf-8", bytes, converted, sizeof(converted))) return 0;
            if (paragraph)
                for (i = 0; converted[i]; i++)
                    if (converted[i] == '\r' || converted[i] == '\n') converted[i] = ' ';
            if (!valid_text(converted) || strlen(converted) >= cap) return 0;
            strcpy(out, converted);
            return 1;
        }
        p = *end ? end + 1 : end;
    }
    return 1;
}

static Client *find_session(const char *cookie) {
    const char *p = cookie;
    int i;
    while (*p) {
        const char *end;
        while (*p == ' ' || *p == ';') p++;
        end = strchr(p, ';');
        if (!end) end = p + strlen(p);
        if ((size_t)(end - p) == 74 && !memcmp(p, "retro_sid=", 10)) {
            for (i = 0; i < MAX_CLIENTS; i++)
                if ((clients[i].type == CONNECTION_SESSION) && !memcmp(clients[i].token, p + 10, 64)) {
                    Client *s = &clients[i];
                    if (time(NULL) - s->last_active >= session_ttl) return NULL;
                    s->last_active = time(NULL);
                    return s;
                }
        }
        p = *end ? end + 1 : end;
    }
    return NULL;
}

static void close_session(Client *s, const char *kind) {
    record_event(s, kind, 0, "logical HTTP cookie session ended");
    s->type = CONNECTION_NONE;
    s->nickname[0] = 0;
    broadcast_users();
}

static Client *create_session(const char *encoding) {
    int i, count = 0, free_slot = -1;
    for (i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].type == CONNECTION_SESSION) count++;
        if (!client_in_use(&clients[i]) && free_slot < 0) free_slot = i;
    }
    if (count >= 32 || free_slot < 0) return NULL;
    {
        Client *s = &clients[free_slot];
        memset(s, 0, sizeof(*s));
        s->fd = -1;
        s->type = CONNECTION_SESSION;
        s->id = next_id++;
        s->connected_at = s->last_active = time(NULL);
        strcpy(s->source, "ie5");
        strcpy(s->encoding, encoding);
        if (!random_token(s->token) || !random_token(s->csrf)) {
            s->type = CONNECTION_NONE;
            return NULL;
        }
        return s;
    }
}

static void redirect(Client *c, const char *location, const char *token) {
    char headers[512];
    if (token && *token)
        snprintf(headers, sizeof(headers),
                 "Location: %s\r\nSet-Cookie: retro_sid=%s; Path=/legacy; HttpOnly; SameSite=Lax\r\n", location, token);
    else if (token)
        snprintf(headers, sizeof(headers),
                 "Location: %s\r\nSet-Cookie: retro_sid=; Path=/legacy; Max-Age=0; Expires=Thu, 01 Jan 1970 "
                 "00:00:00 GMT\r\n",
                 location);
    else
        snprintf(headers, sizeof(headers), "Location: %s\r\n", location);
    send_http(c, 302, "text/plain; charset=utf-8", "Redirect", 8, headers, 0);
}

static void start_form(Text *t, Client *s, const char *action) {
    append_html(t,
                "<form method=\"POST\" action=\"/legacy/action\"><input type=\"hidden\" name=\"csrf\" "
                "value=\"%s\"><input type=\"hidden\" name=\"action\" value=\"%s\">",
                s->csrf, action);
}

static void append_form(Text *t, Client *s, const char *action, const char *fields) {
    start_form(t, s, action);
    append_html(t, "%s</form>", fields);
}

/* Unrepresentable code points become HTML entities, rather than '?' or a broken page. */
static int encode_html(const char *encoding, const char *text, char *out, size_t cap) {
    const unsigned char *p = (const unsigned char *)text;
    size_t used = 0;
    if (convert_encoding("utf-8", encoding, text, out, cap)) return 1;
    while (*p) {
        char unit[8] = {0}, encoded[32];
        size_t width = 1, n;
        uint32_t value;
        int i;
        if (*p < 128) {
            encoded[0] = (char)*p;
            encoded[1] = 0;
        } else {
            width = *p < 0xe0 ? 2 : (*p < 0xf0 ? 3 : 4);
            memcpy(unit, p, width);
            if (!convert_encoding("utf-8", encoding, unit, encoded, sizeof(encoded))) {
                value = *p & (width == 2 ? 31 : (width == 3 ? 15 : 7));
                for (i = 1; i < (int)width; i++) value = (value << 6) | (p[i] & 63);
                snprintf(encoded, sizeof(encoded), "&#%u;", value);
            }
        }
        n = strlen(encoded);
        if (n >= cap - used) return 0;
        memcpy(out + used, encoded, n);
        used += n;
        p += width;
    }
    out[used] = 0;
    return 1;
}

typedef struct {
    char title[LINE_SIZE], body[LINE_SIZE], text[LINE_SIZE];
} LegacyDraft;

static void render_legacy_page(Client *request, Client *s, const char *encoding, const char *view, const char *post_id,
                               const char *message, int status, const LegacyDraft *draft) {
    Text t = {0};
    char encoded[SEND_SIZE - 1536], type[96];
    int i;
    const char *charset = !strcmp(encoding, "cp949") ? "windows-949" : encoding;
    append_html(&t,
                "<!DOCTYPE HTML PUBLIC \"-//W3C//DTD HTML 4.01 Transitional//EN\"><html "
                "lang=\"ko\"><head><meta http-equiv=\"Content-Type\" content=\"text/html; charset=%s\">",
                charset);
    if (s && !strcmp(view, "chat")) append_html(&t, "<meta http-equiv=\"refresh\" content=\"4; URL=/legacy\">");
    append_html(&t, "<title>RETRO LINK - PC통신</title></head><body bgcolor=\"#102c91\" text=\"#f2f3ff\" "
                    "link=\"#ffe58b\" vlink=\"#ffe58b\"><center><table width=\"760\" cellpadding=\"12\" "
                    "cellspacing=\"0\" border=\"1\" bordercolor=\"#96a8e3\"><tr><td><font face=\"굴림체, "
                    "Courier New\" size=\"5\"><b>RETRO LINK / 레트로 "
                    "PC통신</b></font></td></tr><tr><td><font face=\"굴림체, Courier New\">");
    if (message && *message) { html_value(&t, "<p>", message, "</p>"); }
    if (!s) {
        append_html(&t,
                    "<h2>서로 다른 시대를 하나의 서버로</h2><p>어서 오세요. 닉네임을 입력해 접속하세요.</p><form "
                    "method=\"POST\" action=\"/legacy/login?encoding=%s\">닉네임 <input name=\"nick\" "
                    "maxlength=\"16\" size=\"20\"><input type=\"submit\" value=\"접속\"></form><p>화면 인코딩 선택: "
                    "<a href=\"/legacy?encoding=cp949\">CP949</a> | <a href=\"/legacy?encoding=euc-kr\">EUC-KR</a> | "
                    "<a href=\"/legacy?encoding=utf-8\">UTF-8</a></p><p><a href=\"/\">최신 브라우저 관찰 "
                    "화면</a></p>",
                    encoding);
    } else {
        append_html(&t, "<p>접속: <b>");
        escape_html(&t, s->nickname);
        append_html(&t,
                    "</b> / HTTP 세션 #%u / 유휴 만료 %d초</p><p><a href=\"/legacy?view=chat\">1 대화방</a> "
                    "| <a href=\"/legacy?view=users\">2 접속자</a> | <a href=\"/legacy?view=board\">3 "
                    "게시판</a> | <a href=\"/legacy?view=logout\">0 종료</a></p>",
                    s->id, session_ttl);
        if (!strcmp(view, "users")) {
            append_html(&t, "<h3>접속자 목록</h3>");
            for (i = 0; i < MAX_CLIENTS; i++)
                if (client_in_use(&clients[i]) && clients[i].nickname[0] && !clients[i].close_now) {
                    escape_html(&t, clients[i].nickname);
                    append_html(&t, " [%s]<br>", clients[i].source);
                }
        } else if (!strcmp(view, "board")) {
            append_html(&t, "<h3>게시판</h3>");
            for (i = post_count - 1; i >= 0 && i >= post_count - 50; i--) {
                append_html(&t, "<p><a href=\"/legacy?view=read&amp;id=%u\">#%u ", posts[i].id, posts[i].id);
                escape_html(&t, posts[i].title);
                html_value(&t, "</a> / ", posts[i].nickname, "</p>");
            }
            append_html(&t, "<p><a href=\"/legacy?view=write\">새 글 작성</a></p>");
        } else if (!strcmp(view, "write")) {
            append_html(&t, "<h3>게시글 작성</h3>");
            start_form(&t, s, "post");
            append_html(&t, "제목 <input name=\"title\" maxlength=\"60\" size=\"40\" value=\"");
            if (draft) escape_html(&t, draft->title);
            append_html(&t, "\"><br>본문 (한 문단)<br><textarea name=\"body\" rows=\"5\" cols=\"60\">");
            if (draft) escape_html(&t, draft->body);
            append_html(&t, "</textarea><br><input type=\"submit\" value=\"저장\"></form>");
        } else if (!strcmp(view, "read")) {
            Post *found = find_post(post_id);
            if (found) {
                append_html(&t, "<h3>");
                escape_html(&t, found->title);
                append_html(&t, "</h3><p>#%u / ", found->id);
                escape_html(&t, found->nickname);
                html_value(&t, "</p><p>", found->body, "</p>");
            } else {
                append_html(&t, "<p>게시글을 찾을 수 없습니다.</p>");
                status = 404;
            }
            append_html(&t, "<p><a href=\"/legacy?view=board\">게시판으로</a></p>");
        } else if (!strcmp(view, "logout")) {
            append_form(&t, s, "quit", "<p>접속을 종료합니다.</p><input type=\"submit\" value=\"종료\">");
        } else {
            unsigned start = message_seq > 8 ? message_seq - 8 : 0, j;
            append_html(&t, "<h3>공용 대화방</h3><p>수신 화면은 4초마다 갱신합니다. 최근 8개 메시지를 "
                            "표시합니다.</p><p><a href=\"/legacy?view=compose\">메시지 입력 (자동 새로고침 "
                            "없음)</a> | <a href=\"/legacy\">새로고침</a></p><hr>");
            for (j = start; j < message_seq; j++) {
                Message *m = &history[j % CHAT_HISTORY];
                html_value(&t, "<b>", m->nickname, "</b> &gt; ");
                escape_html(&t, m->text);
                append_html(&t, "<br>");
            }
            append_html(&t, "<hr>");
            if (!strcmp(view, "compose")) {
                start_form(&t, s, "say");
                append_html(&t, "메시지 <input name=\"text\" maxlength=\"300\" size=\"60\" value=\"");
                if (draft) escape_html(&t, draft->text);
                append_html(&t, "\"><input type=\"submit\" value=\"전송\"></form>");
            }
        }
        append_html(&t, "<hr><font size=\"2\">상태: HTTP 쿠키 세션 유지 중. 각 HTTP 응답 후 TCP 연결은 닫힙니다.<br>");
        {
            unsigned long start = event_seq > 4 ? event_seq - 4 : 0, j;
            for (j = start; j < event_seq; j++) {
                Event *e = &events[j % EVENT_HISTORY];
                append_html(&t, "#%lu %s / %zu bytes<br>", j + 1, e->kind, e->bytes);
            }
        }
        append_html(&t, "</font>");
    }
    append_html(&t,
                "</font></td></tr><tr><td><font size=\"2\">IE5 HTTP / %s / C 서버 직접 처리<br>전화 회선이나 "
                "모뎀으로 연결하지 않습니다.</font></td></tr></table></center></body></html>",
                encoding);
    if (t.failed || !encode_html(encoding, t.data, encoded, sizeof(encoded))) {
        send_http_error(request, 500, "Page too large or encoding failed.");
        return;
    }
    snprintf(type, sizeof(type), "text/html; charset=%s", charset);
    send_http(request, status, type, encoded, strlen(encoded), NULL, 0);
}

static void handle_legacy_request(Client *c, const Http *h, const char *path, const char *query, const char *body) {
    Client *s = find_session(h->cookie);
    char encoding[16] = "", view[24] = "", id[24] = "";
    strcpy(c->source, "ie5");
    c->session_user = s ? s->id : 0;
    if (!read_form_field(query, "encoding", "utf-8", encoding, sizeof(encoding), 0) ||
        !read_form_field(query, "view", "utf-8", view, sizeof(view), 0) ||
        !read_form_field(query, "id", "utf-8", id, sizeof(id), 0)) {
        send_http_error(c, 400, "Invalid query.");
        return;
    }
    if (s && strcmp(path, "/legacy/login"))
        strcpy(encoding, s->encoding);
    else {
        char selected[16];
        strcpy(selected, encoding_name(encoding));
        strcpy(encoding, selected);
    }
    if (!*view) strcpy(view, "chat");
    if (!strcmp(path, "/legacy") && (!strcmp(h->method, "GET") || !strcmp(h->method, "HEAD"))) {
        render_legacy_page(c, s, encoding, view, id, NULL, 200, NULL);
        return;
    }
    if (strcmp(h->method, "POST")) {
        send_http_error(c, 405, "Use POST for forms.");
        return;
    }
    if (strncmp(h->content_type, "application/x-www-form-urlencoded", 33) ||
        (h->content_type[33] && h->content_type[33] != ';')) {
        send_http_error(c, 400, "HTML form encoding required.");
        return;
    }
    record_event(c, "request", h->length, "HTTP form dispatched to C service");
    if (!strcmp(path, "/legacy/login")) {
        char nickname[49];
        Client *fresh;
        if (!read_form_field(body, "nick", encoding, nickname, sizeof(nickname), 0)) {
            render_legacy_page(c, NULL, encoding, "chat", "", "Invalid nickname encoding or size.", 400, NULL);
            return;
        }
        fresh = create_session(encoding);
        if (!fresh) {
            send_http_error(c, 503, "Session limit reached.");
            return;
        }
        login_client(fresh, nickname, "ie5");
        if (!fresh->nickname[0]) {
            char message[256];
            strcpy(message, fresh->last_error);
            fresh->type = CONNECTION_NONE;
            render_legacy_page(c, NULL, encoding, "chat", "", message, 400, NULL);
            return;
        }
        if (s) close_session(s, "logout");
        c->session_user = fresh->id;
        redirect(c, "/legacy", fresh->token);
        return;
    }
    if (strcmp(path, "/legacy/action")) {
        send_http_error(c, 404, "Unknown endpoint.");
        return;
    }
    if (!s) {
        render_legacy_page(c, NULL, encoding, "chat", "", "세션이 만료되었습니다. 다시 접속하세요.", 200, NULL);
        return;
    }
    {
        char csrf[65], action[16];
        unsigned diff = 0;
        size_t i;
        LegacyDraft draft = {0};
        if (!read_form_field(body, "csrf", encoding, csrf, sizeof(csrf), 0) ||
            !read_form_field(body, "action", encoding, action, sizeof(action), 0) || strlen(csrf) != 64) {
            send_http_error(c, 403, "Invalid form token.");
            return;
        }
        for (i = 0; i < 64; i++) diff |= (unsigned char)csrf[i] ^ (unsigned char)s->csrf[i];
        if (diff) {
            send_http_error(c, 403, "Invalid form token.");
            return;
        }
        s->last_error[0] = 0;
        if (!strcmp(action, "say")) {
            if (!read_form_field(body, "text", encoding, draft.text, sizeof(draft.text), 0))
                send_error(s, "Invalid message encoding or size.");
            else
                send_message(s, draft.text);
        } else if (!strcmp(action, "post")) {
            if (!read_form_field(body, "title", encoding, draft.title, sizeof(draft.title), 0) ||
                !read_form_field(body, "body", encoding, draft.body, sizeof(draft.body), 1))
                send_error(s, "Invalid post encoding or size.");
            else
                write_post(s, draft.title, draft.body);
        } else if (!strcmp(action, "quit")) {
            close_session(s, "logout");
            redirect(c, "/legacy", "");
            return;
        } else
            send_error(s, "Unknown form action.");
        if (s->last_error[0])
            render_legacy_page(c, s, encoding, !strcmp(action, "post") ? "write" : "compose", "", s->last_error, 400,
                               &draft);
        else if (!strcmp(action, "post")) {
            char location[96];
            snprintf(location, sizeof(location), "/legacy?view=read&id=%u", posts[post_count - 1].id);
            redirect(c, location, NULL);
        } else
            redirect(c, "/legacy", NULL);
    }
}

static int copy_header(Http *request, const char *name, const char *value) {
    struct HeaderField {
        const char *name;
        char *value;
        size_t capacity;
    };
    struct HeaderField fields[] = {{"Host", request->host, sizeof(request->host)},
                                   {"Origin", request->origin, sizeof(request->origin)},
                                   {"Upgrade", request->upgrade, sizeof(request->upgrade)},
                                   {"Connection", request->connection, sizeof(request->connection)},
                                   {"Sec-WebSocket-Key", request->wskey, sizeof(request->wskey)},
                                   {"Sec-WebSocket-Version", request->wsversion, sizeof(request->wsversion)},
                                   {"Cookie", request->cookie, sizeof(request->cookie)},
                                   {"Content-Type", request->content_type, sizeof(request->content_type)}};
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
        if (!ascii_equal(fields[i].name, name)) continue;
        if (fields[i].value[0] || strlen(value) >= fields[i].capacity) return 0;
        strcpy(fields[i].value, value);
        return 1;
    }
    return 1;
}

static int parse_http_request(char *data, Http *h) {
    char *line = strstr(data, "\r\n"), *p;
    char extra;
    size_t i;
    if (!line) return 0;
    *line = 0;
    if (sscanf(data, "%7s %2047s %15s %c", h->method, h->target, h->version, &extra) != 3) return 0;
    if (strcmp(h->version, "HTTP/1.0") && strcmp(h->version, "HTTP/1.1")) return 0;
    p = line + 2;
    while (*p) {
        char *colon, *end;
        line = strstr(p, "\r\n");
        if (!line) return 0;
        *line = 0;
        if (!*p) break;
        colon = strchr(p, ':');
        if (!colon) return 0;
        *colon++ = 0;
        for (i = 0; p[i]; i++)
            if (!isalnum((unsigned char)p[i]) && p[i] != '-') return 0;
        if (!*p) return 0;
        while (*colon == ' ' || *colon == '\t') colon++;
        end = colon + strlen(colon);
        while (end > colon && (end[-1] == ' ' || end[-1] == '\t')) *--end = 0;
        if (ascii_equal(p, "Transfer-Encoding")) return -501;
        if (ascii_equal(p, "Content-Length")) {
            size_t n = 0;
            if (h->has_length || !*colon) return 0;
            h->has_length = 1;
            for (i = 0; colon[i]; i++) {
                if (!isdigit((unsigned char)colon[i])) return 0;
                n = n * 10 + (size_t)(colon[i] - '0');
                if (n > 8192) return -413;
            }
            h->length = n;
        } else if (!copy_header(h, p, colon))
            return 0;
        p = line + 2;
    }
    if (!strcmp(h->version, "HTTP/1.1") && !h->host[0]) return 0;
    if (!strcmp(h->method, "POST") && !h->has_length) return -411;
    return 1;
}

static int origin_allowed(const Http *h) {
    char expected[300];
    if (!h->origin[0]) return 1;
    snprintf(expected, sizeof(expected), "http://%s", h->host);
    return ascii_equal(expected, h->origin);
}

static void upgrade_websocket(Client *c, const Http *h, int observe) {
    char combined[128], accept[32], reply[256];
    unsigned char digest[20];
    size_t i;
    int n;
    if (strcmp(h->method, "GET") || strcmp(h->version, "HTTP/1.1") || !ascii_equal(h->upgrade, "websocket") ||
        !has_token(h->connection, "upgrade") || strcmp(h->wsversion, "13") || h->length || strlen(h->wskey) != 24 ||
        h->wskey[22] != '=' || h->wskey[23] != '=') {
        send_http_error(c, 400, "Invalid WebSocket handshake.");
        return;
    }
    for (i = 0; i < 22; i++)
        if (!isalnum((unsigned char)h->wskey[i]) && h->wskey[i] != '+' && h->wskey[i] != '/') {
            send_http_error(c, 400, "Invalid WebSocket key.");
            return;
        }
    snprintf(combined, sizeof(combined), "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", h->wskey);
    sha1_digest((unsigned char *)combined, strlen(combined), digest);
    base64_encode(digest, 20, accept);
    n = snprintf(reply, sizeof(reply),
                 "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: "
                 "Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n",
                 accept);
    queue_bytes(c, reply, (size_t)n);
    c->type = CONNECTION_WEBSOCKET;
    c->observer = observe;
    strcpy(c->source, observe ? "observer" : "web");
    if (observe) {
        unsigned long start = event_seq > EVENT_HISTORY ? event_seq - EVENT_HISTORY : 0, j;
        int first = 1;
        send_json(c, "{\"type\":\"events\",\"events\":[");
        for (j = start; j < event_seq; j++) {
            const char *json = events[j % EVENT_HISTORY].json;
            send_json(c, "%s%.*s", first ? "" : ",", (int)strlen(json) - 1, json);
            first = 0;
        }
        send_json(c, "]}\n");
    }
}

static const struct {
    const char *url, *file, *type;
} web_files[] = {{"/", "index.html", "text/html; charset=utf-8"},
                 {"/static/style.css", "static/style.css", "text/css; charset=utf-8"},
                 {"/static/app.js", "static/app.js", "text/javascript; charset=utf-8"}};

static int read_web_file(const char *name, char *data, size_t capacity) {
    char path[2048];
    long size;
    if (snprintf(path, sizeof(path), "%s/%s", web_root, name) >= (int)sizeof(path)) return -1;
    FILE *file = fopen(path, "rb");
    if (!file) return -1;
    int ok = !fseek(file, 0, SEEK_END) && (size = ftell(file)) > 0 && (size_t)size < capacity;
    if (ok) {
        rewind(file);
        ok = fread(data, 1, (size_t)size, file) == (size_t)size;
    }
    if (fclose(file)) ok = 0;
    return ok ? (int)size : -1;
}

static void handle_http_request(Client *c, const Http *h, const char *body) {
    char path[2048], *query;
    int head = !strcmp(h->method, "HEAD");
    c->head_response = head;
    snprintf(path, sizeof(path), "%s", h->target);
    query = strchr(path, '?');
    if (query)
        *query++ = 0;
    else
        query = path + strlen(path);
    if (!origin_allowed(h)) {
        send_http_error(c, 403, "Origin rejected.");
        return;
    }
    if (!strcmp(path, "/ws") || !strcmp(path, "/events")) {
        upgrade_websocket(c, h, !strcmp(path, "/events"));
        return;
    }
    if (!strcmp(path, "/legacy") || !strcmp(path, "/legacy/login") || !strcmp(path, "/legacy/action")) {
        handle_legacy_request(c, h, path, query, body);
        return;
    }
    if (strcmp(h->method, "GET") && !head) {
        send_http_error(c, 405, "Use GET or HEAD.");
        return;
    }
    if (!strcmp(path, "/health")) {
        char json[160];
        int count = 0, i;
        for (i = 0; i < MAX_CLIENTS; i++)
            if (clients[i].type == CONNECTION_SESSION) count++;
        snprintf(json, sizeof(json), "{\"server\":\"C\",\"c_server\":true,\"legacy_sessions\":%d}", count);
        send_http(c, 200, "application/json; charset=utf-8", json, strlen(json), NULL, head);
        return;
    }
    for (size_t i = 0; i < sizeof(web_files) / sizeof(web_files[0]); i++) {
        if (strcmp(path, web_files[i].url)) continue;
        char data[SEND_SIZE - 2048];
        int size = read_web_file(web_files[i].file, data, sizeof(data));
        if (size < 0)
            send_http_error(c, 404, "Cannot read web file. Check --web-root.");
        else
            send_http(c, 200, web_files[i].type, data, (size_t)size, NULL, head);
        return;
    }
    send_http_error(c, 404, "Not found.");
}

static void handle_web_input(Client *c, const char *bytes, size_t n) {
    if (n >= REQUEST_SIZE - c->request_length) {
        if (c->type == CONNECTION_WEBSOCKET)
            close_websocket(c, 1009);
        else
            send_http_error(c, 413, "Request too large.");
        return;
    }
    memcpy(c->request_buffer + c->request_length, bytes, n);
    c->request_length += n;
    if (c->type == CONNECTION_WEBSOCKET) {
        handle_websocket_frames(c);
        return;
    }
    {
        char *end = NULL;
        size_t header_size, consumed, left, j;
        Http request = {0};
        char headers[8193], body[8193];
        int parsed;
        for (j = 3; j < c->request_length; j++)
            if (!memcmp(c->request_buffer + j - 3, "\r\n\r\n", 4)) {
                end = (char *)c->request_buffer + j - 3;
                break;
            }
        if (!end) {
            if (c->request_length > 8192) send_http_error(c, 431, "Headers too large.");
            return;
        }
        header_size = (size_t)(end - (char *)c->request_buffer) + 4;
        if (header_size > 8192) {
            send_http_error(c, 431, "Headers too large.");
            return;
        }
        if (memchr(c->request_buffer, 0, header_size)) {
            send_http_error(c, 400, "NUL in headers.");
            return;
        }
        memcpy(headers, c->request_buffer, header_size);
        headers[header_size] = 0;
        parsed = parse_http_request(headers, &request);
        if (parsed != 1) {
            send_http_error(c, parsed < 0 ? -parsed : 400, "Invalid HTTP request.");
            return;
        }
        if (c->request_length < header_size + request.length) return;
        if (memchr(c->request_buffer + header_size, 0, request.length)) {
            send_http_error(c, 400, "NUL in form body.");
            return;
        }
        memcpy(body, c->request_buffer + header_size, request.length);
        body[request.length] = 0;
        consumed = header_size + request.length;
        left = c->request_length - consumed;
        handle_http_request(c, &request, body);
        if ((c->type == CONNECTION_WEBSOCKET) && !c->close_after_send) {
            memmove(c->request_buffer, c->request_buffer + consumed, left);
            c->request_length = left;
            handle_websocket_frames(c);
        } else
            c->request_length = 0;
    }
}

/* 7. 소켓 연결과 게시판 복원 */
static int open_listener(const char *host, int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    int one = 1;
    if (fd == -1) return -1;
    if (fd >= FD_SETSIZE) {
        close(fd);
        return -1;
    }
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (char *)&one, sizeof(one));
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, host, &a.sin_addr) != 1 || bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0 ||
        listen(fd, 16) != 0 || set_nonblocking(fd) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* Telnet 또는 HTTP 연결을 받아 비어 있는 사용자 슬롯에 등록한다. */
static void accept_client(int listener, ConnectionType type) {
    int fd = accept(listener, NULL, NULL), slot, send_buffer_size = 16384;
    if (fd < 0) return;
    if (fd >= FD_SETSIZE) {
        close(fd);
        return;
    }
    for (slot = 0; slot < MAX_CLIENTS; slot++)
        if (!client_in_use(&clients[slot])) break;
    if (slot == MAX_CLIENTS || set_nonblocking(fd) != 0) {
        close(fd);
        return;
    }

    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &send_buffer_size, sizeof(send_buffer_size));
    Client *client = &clients[slot];
    memset(client, 0, sizeof(*client));
    client->fd = fd;
    client->id = next_id++;
    client->type = type;
    client->connected_at = client->last_active = client->last_ping = time(NULL);
    strcpy(client->encoding, default_encoding);
    strcpy(client->source, type == CONNECTION_TELNET ? "telnet" : "http");
    record_event(client, "accept", 0, "TCP accepted");

    if (type == CONNECTION_TELNET) {
        terminal_printf(client,
                        "\r\nRETRO LINK / TCP TERMINAL\r\nEncoding: %s\r\n/encoding utf-8|cp949|euc-kr\r\nNickname > ",
                        client->encoding);
    }
}

static int load_posts(void) {
    FILE *file = fopen(board_path, "a+b");
    char line[LINE_SIZE];
    int ok = 1;
    if (!file) return 0;
    rewind(file);
    while (ok && fgets(line, sizeof(line), file)) {
        char *fields[5];
        Post item = {0};
        if (!strchr(line, '\n') || post_count >= MAX_POSTS) {
            ok = 0;
            break;
        }
        line[strcspn(line, "\r\n")] = 0;
        if (split_fields(line, fields, 5) != 5 || sscanf(fields[0], "%u", &item.id) != 1 ||
            sscanf(fields[1], "%lld", &item.at) != 1 || !item.id ||
            (post_count && item.id <= posts[post_count - 1].id)) {
            ok = 0;
            break;
        }
        for (int i = 2; i < 5; i++)
            if (!decode_field(fields[i], 0) || !valid_text(fields[i])) ok = 0;
        if (!ok || strlen(fields[2]) > 48 || strlen(fields[3]) > 180 || strlen(fields[4]) > 1800) {
            ok = 0;
            break;
        }
        strcpy(item.nickname, fields[2]);
        strcpy(item.title, fields[3]);
        strcpy(item.body, fields[4]);
        posts[post_count++] = item;
    }
    if (ferror(file)) ok = 0;
    if (fclose(file)) ok = 0;
    return ok;
}

static int parse_number(const char *text, int allow_zero) {
    char *end;
    long value;
    if (!*text) return -1;
    value = strtol(text, &end, 10);
    if (*end || value < (allow_zero ? 0 : 1) || value > 65535) return -1;
    return (int)value;
}

static int check_web_assets(void) {
    char data[SEND_SIZE - 2048];
    for (size_t i = 0; i < sizeof(web_files) / sizeof(web_files[0]); i++) {
        if (read_web_file(web_files[i].file, data, sizeof(data)) < 0) {
            fprintf(stderr, "Cannot read web asset: %s/%s (check --web-root).\n", web_root, web_files[i].file);
            return 0;
        }
    }
    return 1;
}

/* 실행 옵션은 기본값을 바꿀 때만 지정한다. */
/* 8. 실행 옵션과 select 이벤트 루프: 수업의 echo_select_serv.c에 해당하는 부분 */
static int read_options(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        const char *option = argv[i];
        if (!strcmp(option, "--help")) {
            puts("Retro Link C server\n"
                 "  --host IPv4         default 0.0.0.0\n"
                 "  --telnet-port PORT  default 2323\n"
                 "  --http-port PORT    default 8080; 0 disables web\n"
                 "  --board PATH        default board.tsv\n"
                 "  --web-root PATH     default web\n"
                 "  --session-ttl SEC   default 900\n"
                 "  --encoding NAME     cp949, euc-kr or utf-8\n"
                 "C process only; no Python bridge.");
            return 0;
        }
        if (++i >= argc) {
            fprintf(stderr, "Options require a value.\n");
            return -1;
        }
        const char *value = argv[i];
        if (!strcmp(option, "--host"))
            bind_address = value;
        else if (!strcmp(option, "--telnet-port"))
            telnet_port = parse_number(value, 0);
        else if (!strcmp(option, "--http-port"))
            http_port = parse_number(value, 1);
        else if (!strcmp(option, "--board"))
            board_path = value;
        else if (!strcmp(option, "--web-root"))
            web_root = value;
        else if (!strcmp(option, "--session-ttl"))
            session_ttl = parse_number(value, 0);
        else if (!strcmp(option, "--encoding"))
            default_encoding = value;
        /* 이전 시험 명령과의 호환: 중계 포트는 0만 허용한다. */
        else if (!strcmp(option, "--relay-port") && !strcmp(value, "0"))
            continue;
        else {
            fprintf(stderr, "Unknown option or value: %s %s\n", option, value);
            return -1;
        }
    }
    if (telnet_port < 1 || http_port < 0 || session_ttl < 1 || http_port == telnet_port ||
        (strcmp(default_encoding, "utf-8") && strcmp(default_encoding, "cp949") &&
         strcmp(default_encoding, "euc-kr"))) {
        fprintf(stderr, "Invalid port, duplicate listener port, session lifetime or encoding. Use --help.\n");
        return -1;
    }
    return 1;
}

/* 보낼 내용이 있는 소켓만 쓰기 집합에 넣는다. */
static int prepare_fd_sets(int telnet_listener, int web_listener, fd_set *reads, fd_set *writes) {
    int maximum = telnet_listener;
    FD_ZERO(reads);
    FD_ZERO(writes);
    FD_SET(telnet_listener, reads);
    if (web_listener >= 0) {
        FD_SET(web_listener, reads);
        if (web_listener > maximum) maximum = web_listener;
    }
    for (int i = 0; i < MAX_CLIENTS; i++) {
        Client *client = &clients[i];
        if (client->fd < 0) continue;
        if (!client->close_after_send && !client->close_now) FD_SET(client->fd, reads);
        if (client->send_length) FD_SET(client->fd, writes);
        if (client->fd > maximum) maximum = client->fd;
    }
    return maximum;
}

static void receive_client(Client *client) {
    char data[2048];
    int received = recv(client->fd, data, sizeof(data), 0);
    if (received <= 0) {
        if (received == 0 || !retryable_error()) client->close_now = 1;
        return;
    }
    client->last_active = time(NULL);
    record_event(client, "receive", (size_t)received, "recv returned bytes");
    if (client->type == CONNECTION_TELNET) {
        for (int i = 0; i < received && !client->close_now && !client->close_after_send; i++)
            handle_terminal_byte(client, (unsigned char)data[i]);
    } else
        handle_web_input(client, data, (size_t)received);
}

static void flush_client(Client *client) {
    int sent = send(client->fd, client->send_buffer, client->send_length, 0);
    if (sent > 0) {
        client->send_length -= (size_t)sent;
        memmove(client->send_buffer, client->send_buffer + sent, client->send_length);
        record_event(client, "send", (size_t)sent, "send accepted bytes (delivery not measured)");
    } else if (sent == 0 || !retryable_error())
        client->close_now = 1;
}

static void disconnect_client(Client *client) {
    int logged_in = client->nickname[0] != 0;
    record_event(client, "close", 0, client->close_after_send ? "QUIT" : "EOF, timeout, I/O error or queue limit");
    close(client->fd);
    client->fd = -1;
    client->nickname[0] = 0;
    if (logged_in) broadcast_users();
}

/* 한 사용자의 오류는 해당 연결만 정리한다. */
static void process_clients(fd_set *reads, fd_set *writes) {
    time_t now = time(NULL);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        Client *client = &clients[i];
        if (client->fd < 0) continue;
        if (FD_ISSET(client->fd, reads) && !client->close_now && !client->close_after_send) receive_client(client);
        if (FD_ISSET(client->fd, writes) && client->send_length && !client->close_now) flush_client(client);

        if (!client->nickname[0] && !client->observer && now - client->connected_at > 60) client->close_now = 1;
        if (client->type == CONNECTION_HTTP && now - client->connected_at > 15) client->close_now = 1;
        if (client->type == CONNECTION_WEBSOCKET && now - client->last_ping >= 25 && !client->close_after_send) {
            send_websocket_frame(client, 9, (const unsigned char *)"C", 1);
            client->last_ping = now;
            if (now - client->last_active > 90) close_websocket(client, 1001);
        }
        if (client->close_now || (client->close_after_send && !client->send_length)) disconnect_client(client);
    }
    for (int i = 0; i < MAX_CLIENTS; i++) {
        Client *client = &clients[i];
        if (client->type == CONNECTION_SESSION && now - client->last_active >= session_ttl)
            close_session(client, "expire");
    }
}

int main(int argc, char **argv) {
    int options = read_options(argc, argv);
    if (options < 0) return 1;
    if (options == 0) return 0;
    if (http_port && !check_web_assets()) return 1;
    if (!load_posts()) {
        fprintf(stderr, "Cannot read/create board file: %s (create its directory first; check file format)\n",
                board_path);
        return 1;
    }
    for (int i = 0; i < MAX_CLIENTS; i++) clients[i].fd = -1;
    int telnet_listener = open_listener(bind_address, telnet_port);
    int web_listener = http_port ? open_listener(bind_address, http_port) : -1;
    if (telnet_listener < 0 || (http_port && web_listener < 0)) {
        fprintf(stderr, "Cannot bind TCP listeners.\n");
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, stop_server);
    signal(SIGTERM, stop_server);
    fprintf(stderr, "Retro Link C: Telnet %s:%d, board=%s\n", bind_address, telnet_port, board_path);
    if (http_port)
        fprintf(stderr, "HTTP / WebSocket: http://%s:%d/ (IE5: /legacy), web-root=%s\n", bind_address, http_port,
                web_root);

    while (running) {
        fd_set reads, writes;
        struct timeval timeout = {1, 0};
        int maximum = prepare_fd_sets(telnet_listener, web_listener, &reads, &writes);
        if (select(maximum + 1, &reads, &writes, NULL, &timeout) < 0) {
            if (retryable_error()) continue;
            break;
        }
        if (FD_ISSET(telnet_listener, &reads)) accept_client(telnet_listener, CONNECTION_TELNET);
        if (web_listener >= 0 && FD_ISSET(web_listener, &reads)) accept_client(web_listener, CONNECTION_HTTP);
        process_clients(&reads, &writes);
    }
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].fd >= 0) close(clients[i].fd);
    if (web_listener >= 0) close(web_listener);
    close(telnet_listener);
    return 0;
}
