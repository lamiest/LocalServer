#define _CRT_SECURE_NO_WARNINGS

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <direct.h>
#pragma comment(lib, "Ws2_32.lib")
typedef SOCKET socket_t;
#define INVALID_SOCKET_VALUE INVALID_SOCKET
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
typedef int socket_t;
#define INVALID_SOCKET_VALUE (-1)
#endif

#include <curl/curl.h>

#define SERVER_PORT 8000
#define MESSAGE_TTL_SECONDS (60LL * 60LL)
#define CLEANUP_EVERY_SECONDS 60
#define MAX_MESSAGES_LIMIT 100
#define MAX_HTTP_BODY_BYTES (10u * 1024u * 1024u)
#define MAX_WEBSOCKET_CLIENTS 256
#define MAX_WEBSOCKET_PAYLOAD_BYTES (64u * 1024u)

#define DATA_DIR "data"
#define UPLOAD_DIR "uploads"
#define CHATLOG_PATH "data/chatlog.tsv"

#define GROQ_API_URL "https://api.groq.com/openai/v1/chat/completions"
#define DEFAULT_GROQ_MODEL "llama-3.3-70b-versatile"
#define MAX_MESSAGE_BODY_CHARS 8000
#define MAX_LLM_PROMPT_CHARS 6000

#ifdef _WIN32
typedef CRITICAL_SECTION mutex_t;
static void mutex_init(mutex_t *m) { InitializeCriticalSection(m); }
static void mutex_lock(mutex_t *m) { EnterCriticalSection(m); }
static void mutex_unlock(mutex_t *m) { LeaveCriticalSection(m); }
static void sleep_seconds(int seconds) { Sleep((DWORD)seconds * 1000u); }
static void make_dir(const char *path) { _mkdir(path); }
static void close_socket(socket_t s) { closesocket(s); }
#else
typedef pthread_mutex_t mutex_t;
static void mutex_init(mutex_t *m) { pthread_mutex_init(m, NULL); }
static void mutex_lock(mutex_t *m) { pthread_mutex_lock(m); }
static void mutex_unlock(mutex_t *m) { pthread_mutex_unlock(m); }
static void sleep_seconds(int seconds) { sleep((unsigned int)seconds); }
static void make_dir(const char *path) { mkdir(path, 0755); }
static void close_socket(socket_t s) { close(s); }
#endif

static mutex_t g_chat_mutex;
static mutex_t g_ws_mutex;
static mutex_t g_ws_send_mutex;
static socket_t g_websocket_clients[MAX_WEBSOCKET_CLIENTS];
static int g_websocket_client_count = 0;

static void *xmalloc(size_t size) {
    void *ptr = malloc(size ? size : 1);
    if (!ptr) {
        fprintf(stderr, "Out of memory\n");
        exit(1);
    }
    return ptr;
}

static void *xrealloc(void *ptr, size_t size) {
    void *next = realloc(ptr, size ? size : 1);
    if (!next) {
        fprintf(stderr, "Out of memory\n");
        exit(1);
    }
    return next;
}

static char *str_dup(const char *s) {
    if (!s) s = "";
    size_t n = strlen(s);
    char *out = (char *)xmalloc(n + 1);
    memcpy(out, s, n + 1);
    return out;
}

static char *str_ndup(const char *s, size_t n) {
    char *out = (char *)xmalloc(n + 1);
    memcpy(out, s, n);
    out[n] = '\0';
    return out;
}

static char *trim_copy(const char *s) {
    if (!s) return str_dup("");

    const unsigned char *start = (const unsigned char *)s;
    while (*start && isspace(*start)) {
        start++;
    }

    const unsigned char *end = (const unsigned char *)s + strlen(s);
    while (end > start && isspace(*(end - 1))) {
        end--;
    }

    return str_ndup((const char *)start, (size_t)(end - start));
}

static void lowercase_inplace(char *s) {
    if (!s) return;
    for (; *s; s++) {
        *s = (char)tolower((unsigned char)*s);
    }
}

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} Buffer;

static void buf_init(Buffer *b) {
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static void buf_free(Buffer *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static void buf_reserve(Buffer *b, size_t need) {
    if (need <= b->cap) return;

    size_t next = b->cap ? b->cap : 256;
    while (next < need) {
        next *= 2;
    }

    b->data = (char *)xrealloc(b->data, next);
    b->cap = next;
}

static void buf_append_len(Buffer *b, const char *data, size_t len) {
    if (len == 0) return;
    buf_reserve(b, b->len + len + 1);
    memcpy(b->data + b->len, data, len);
    b->len += len;
    b->data[b->len] = '\0';
}

static void buf_append(Buffer *b, const char *text) {
    if (!text) return;
    buf_append_len(b, text, strlen(text));
}

static void buf_appendf(Buffer *b, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    va_list copy;
    va_copy(copy, args);
    int needed = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);

    if (needed < 0) {
        va_end(args);
        return;
    }

    buf_reserve(b, b->len + (size_t)needed + 1);
    vsnprintf(b->data + b->len, (size_t)needed + 1, fmt, args);
    b->len += (size_t)needed;
    va_end(args);
}

static char *buf_steal(Buffer *b) {
    if (!b->data) {
        return str_dup("");
    }

    char *out = b->data;
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    return out;
}

typedef struct {
    char *key;
    char *value;
} KeyValue;

typedef struct {
    KeyValue *items;
    int count;
    int cap;
} KVArray;

static void kv_init(KVArray *kv) {
    kv->items = NULL;
    kv->count = 0;
    kv->cap = 0;
}

static void kv_free(KVArray *kv) {
    for (int i = 0; i < kv->count; i++) {
        free(kv->items[i].key);
        free(kv->items[i].value);
    }
    free(kv->items);
    kv->items = NULL;
    kv->count = 0;
    kv->cap = 0;
}

static void kv_add_owned(KVArray *kv, char *key, char *value) {
    if (kv->count == kv->cap) {
        kv->cap = kv->cap ? kv->cap * 2 : 8;
        kv->items = (KeyValue *)xrealloc(kv->items, sizeof(KeyValue) * (size_t)kv->cap);
    }

    kv->items[kv->count].key = key ? key : str_dup("");
    kv->items[kv->count].value = value ? value : str_dup("");
    kv->count++;
}


static const char *kv_get(const KVArray *kv, const char *key) {
    for (int i = 0; i < kv->count; i++) {
        if (strcmp(kv->items[i].key, key) == 0) {
            return kv->items[i].value;
        }
    }
    return NULL;
}

static int send_all(socket_t sock, const void *data, size_t length) {
    const char *p = (const char *)data;
    size_t sent = 0;

    while (sent < length) {
        size_t remaining = length - sent;
        int chunk = remaining > 16384 ? 16384 : (int)remaining;
        int result = send(sock, p + sent, chunk, 0);
        if (result <= 0) {
            return 0;
        }
        sent += (size_t)result;
    }

    return 1;
}

static int recv_exact(socket_t sock, unsigned char *data, size_t length) {
    size_t received = 0;

    while (received < length) {
        size_t remaining = length - received;
        int chunk = remaining > 16384 ? 16384 : (int)remaining;
        int result = recv(sock, (char *)data + received, chunk, 0);
        if (result <= 0) {
            return 0;
        }
        received += (size_t)result;
    }

    return 1;
}

static long long now_seconds(void) {
    return (long long)time(NULL);
}

static int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static char *url_decode_len(const char *value, size_t len) {
    Buffer out;
    buf_init(&out);

    for (size_t i = 0; i < len; i++) {
        char c = value[i];
        if (c == '+') {
            buf_append_len(&out, " ", 1);
        } else if (c == '%' && i + 2 < len) {
            int hi = hex_value(value[i + 1]);
            int lo = hex_value(value[i + 2]);
            if (hi >= 0 && lo >= 0) {
                char decoded = (char)((hi << 4) | lo);
                buf_append_len(&out, &decoded, 1);
                i += 2;
            } else {
                buf_append_len(&out, &c, 1);
            }
        } else {
            buf_append_len(&out, &c, 1);
        }
    }

    return buf_steal(&out);
}

static char *url_decode(const char *value) {
    return url_decode_len(value ? value : "", value ? strlen(value) : 0);
}

static char *percent_encode(const char *value) {
    Buffer out;
    buf_init(&out);
    if (!value) value = "";

    for (const unsigned char *p = (const unsigned char *)value; *p; p++) {
        unsigned char c = *p;
        int safe = isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~';
        if (safe) {
            char ch = (char)c;
            buf_append_len(&out, &ch, 1);
        } else {
            buf_appendf(&out, "%%%02X", (unsigned int)c);
        }
    }

    return buf_steal(&out);
}

static char *json_escape(const char *value) {
    Buffer out;
    buf_init(&out);
    if (!value) value = "";

    for (const unsigned char *p = (const unsigned char *)value; *p; p++) {
        unsigned char c = *p;
        switch (c) {
            case '\\': buf_append(&out, "\\\\"); break;
            case '"': buf_append(&out, "\\\""); break;
            case '\b': buf_append(&out, "\\b"); break;
            case '\f': buf_append(&out, "\\f"); break;
            case '\n': buf_append(&out, "\\n"); break;
            case '\r': buf_append(&out, "\\r"); break;
            case '\t': buf_append(&out, "\\t"); break;
            default:
                if (c < 0x20) {
                    buf_appendf(&out, "\\u%04X", (unsigned int)c);
                } else {
                    char ch = (char)c;
                    buf_append_len(&out, &ch, 1);
                }
        }
    }

    return buf_steal(&out);
}

static void parse_key_value_string(const char *body, KVArray *out) {
    if (!body) body = "";
    size_t len = strlen(body);
    size_t start = 0;

    while (start <= len) {
        size_t amp = start;
        while (amp < len && body[amp] != '&') {
            amp++;
        }

        size_t eq = start;
        while (eq < amp && body[eq] != '=') {
            eq++;
        }

        if (eq < amp) {
            char *key = url_decode_len(body + start, eq - start);
            char *value = url_decode_len(body + eq + 1, amp - eq - 1);
            kv_add_owned(out, key, value);
        } else if (amp > start) {
            char *key = url_decode_len(body + start, amp - start);
            kv_add_owned(out, key, str_dup(""));
        }

        if (amp >= len) break;
        start = amp + 1;
    }
}

static void parse_cookies(const char *cookie_header, KVArray *out) {
    if (!cookie_header) return;
    const char *start = cookie_header;

    while (*start) {
        while (*start == ' ' || *start == ';') start++;
        const char *end = strchr(start, ';');
        if (!end) end = start + strlen(start);

        const char *eq = memchr(start, '=', (size_t)(end - start));
        if (eq) {
            char *raw_key = str_ndup(start, (size_t)(eq - start));
            char *raw_value = str_ndup(eq + 1, (size_t)(end - eq - 1));
            char *key = trim_copy(raw_key);
            char *value = trim_copy(raw_value);
            kv_add_owned(out, key, value);
            free(raw_key);
            free(raw_value);
        }

        start = *end ? end + 1 : end;
    }
}

static char *safe_filename(const char *filename) {
    char *decoded = url_decode(filename ? filename : "upload.bin");
    Buffer out;
    buf_init(&out);

    for (const unsigned char *p = (const unsigned char *)decoded; *p; p++) {
        unsigned char c = *p;
        char ch = (isalnum(c) || c == '.' || c == '-' || c == '_') ? (char)c : '_';
        buf_append_len(&out, &ch, 1);
    }

    free(decoded);
    char *name = buf_steal(&out);

    if (name[0] == '\0' || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        free(name);
        name = str_dup("upload.bin");
    }

    size_t len = strlen(name);
    if (len > 120) {
        char *shorter = str_dup(name + len - 120);
        free(name);
        name = shorter;
    }

    return name;
}


static void *find_bytes(const void *haystack, size_t haystack_len, const void *needle, size_t needle_len) {
    const unsigned char *h = (const unsigned char *)haystack;
    const unsigned char *n = (const unsigned char *)needle;
    if (needle_len == 0) return (void *)h;
    if (haystack_len < needle_len) return NULL;
    for (size_t i = 0; i <= haystack_len - needle_len; i++) {
        if (h[i] == n[0] && memcmp(h + i, n, needle_len) == 0) {
            return (void *)(h + i);
        }
    }
    return NULL;
}

static char *multipart_boundary_from_content_type(const char *content_type) {
    if (!content_type) return str_dup("");
    const char *p = strstr(content_type, "boundary=");
    if (!p) return str_dup("");
    p += strlen("boundary=");
    if (*p == '"') {
        const char *end = strchr(p + 1, '"');
        if (!end) return str_dup("");
        return str_ndup(p + 1, (size_t)(end - (p + 1)));
    }
    const char *end = p;
    while (*end && *end != ';' && !isspace((unsigned char)*end)) {
        end++;
    }
    return str_ndup(p, (size_t)(end - p));
}

static char *extract_quoted_header_value(const char *headers, const char *name) {
    Buffer pattern;
    buf_init(&pattern);
    buf_appendf(&pattern, "%s=\"", name);
    char *pattern_text = buf_steal(&pattern);
    const char *start = strstr(headers, pattern_text);
    free(pattern_text);
    if (!start) return str_dup("");
    start = strchr(start, '"');
    if (!start) return str_dup("");
    start++;
    const char *end = strchr(start, '"');
    if (!end) return str_dup("");
    return str_ndup(start, (size_t)(end - start));
}

static int save_first_multipart_file(const char *content_type, char *body, size_t body_len, char **filename_out, size_t *size_out) {
    char *boundary = multipart_boundary_from_content_type(content_type);
    if (!boundary || boundary[0] == '\0') {
        free(boundary);
        return 0;
    }

    Buffer marker_buf;
    buf_init(&marker_buf);
    buf_append(&marker_buf, "--");
    buf_append(&marker_buf, boundary);
    char *marker = buf_steal(&marker_buf);
    size_t marker_len = strlen(marker);

    char *body_start = body;
    char *body_end = body + body_len;
    char *part = (char *)find_bytes(body_start, body_len, marker, marker_len);

    while (part) {
        part += marker_len;
        if (part + 2 <= body_end && part[0] == '-' && part[1] == '-') {
            break;
        }
        if (part + 2 <= body_end && part[0] == '\r' && part[1] == '\n') {
            part += 2;
        } else if (part < body_end && part[0] == '\n') {
            part += 1;
        }

        char *headers_end = (char *)find_bytes(part, (size_t)(body_end - part), "\r\n\r\n", 4);
        size_t separator_len = 4;
        if (!headers_end) {
            headers_end = (char *)find_bytes(part, (size_t)(body_end - part), "\n\n", 2);
            separator_len = 2;
        }
        if (!headers_end) {
            break;
        }

        char *headers = str_ndup(part, (size_t)(headers_end - part));
        char *raw_filename = extract_quoted_header_value(headers, "filename");
        char *data_start = headers_end + separator_len;
        char *next = (char *)find_bytes(data_start, (size_t)(body_end - data_start), marker, marker_len);
        if (!next) {
            free(headers);
            free(raw_filename);
            break;
        }

        if (raw_filename[0] != '\0') {
            char *data_end = next;
            if (data_end - data_start >= 2 && data_end[-2] == '\r' && data_end[-1] == '\n') {
                data_end -= 2;
            } else if (data_end > data_start && data_end[-1] == '\n') {
                data_end -= 1;
            }

            char *filename = safe_filename(raw_filename);
            Buffer path;
            buf_init(&path);
            buf_appendf(&path, "%s/%s", UPLOAD_DIR, filename);
            char *destination = buf_steal(&path);
            size_t file_len = (size_t)(data_end - data_start);

            FILE *f = fopen(destination, "wb");
            if (!f) {
                free(headers);
                free(raw_filename);
                free(filename);
                free(destination);
                free(marker);
                free(boundary);
                return 0;
            }
            if (file_len > 0) {
                fwrite(data_start, 1, file_len, f);
            }
            fclose(f);

            *filename_out = filename;
            *size_out = file_len;
            free(headers);
            free(raw_filename);
            free(destination);
            free(marker);
            free(boundary);
            return 1;
        }

        free(headers);
        free(raw_filename);
        part = next;
    }

    free(marker);
    free(boundary);
    return 0;
}

static char *read_text_file(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        if (out_len) *out_len = 0;
        return NULL;
    }

    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        if (out_len) *out_len = 0;
        return NULL;
    }

    long size = ftell(f);
    if (size < 0) {
        fclose(f);
        if (out_len) *out_len = 0;
        return NULL;
    }

    rewind(f);
    char *data = (char *)xmalloc((size_t)size + 1);
    size_t read_count = fread(data, 1, (size_t)size, f);
    fclose(f);
    data[read_count] = '\0';
    if (out_len) *out_len = read_count;
    return data;
}

static char *replace_all(const char *text, const char *from, const char *to) {
    Buffer out;
    buf_init(&out);

    if (!text) text = "";
    if (!from || !*from) return str_dup(text);
    if (!to) to = "";

    size_t from_len = strlen(from);
    const char *p = text;

    while (*p) {
        const char *found = strstr(p, from);
        if (!found) {
            buf_append(&out, p);
            break;
        }

        buf_append_len(&out, p, (size_t)(found - p));
        buf_append(&out, to);
        p = found + from_len;
    }

    return buf_steal(&out);
}

typedef struct {
    long long id;
    char *username;
    char *body;
    char *source;
    long long created_at;
    long long expires_at;
} ChatMessage;

typedef struct {
    ChatMessage *items;
    int count;
    int cap;
} ChatMessageList;

static void chat_message_free(ChatMessage *msg) {
    free(msg->username);
    free(msg->body);
    free(msg->source);
    msg->username = NULL;
    msg->body = NULL;
    msg->source = NULL;
}

static ChatMessage chat_message_clone(const ChatMessage *src) {
    ChatMessage out;
    out.id = src->id;
    out.username = str_dup(src->username);
    out.body = str_dup(src->body);
    out.source = str_dup(src->source);
    out.created_at = src->created_at;
    out.expires_at = src->expires_at;
    return out;
}

static void msg_list_init(ChatMessageList *list) {
    list->items = NULL;
    list->count = 0;
    list->cap = 0;
}

static void msg_list_free(ChatMessageList *list) {
    for (int i = 0; i < list->count; i++) {
        chat_message_free(&list->items[i]);
    }
    free(list->items);
    list->items = NULL;
    list->count = 0;
    list->cap = 0;
}

static void msg_list_push_owned(ChatMessageList *list, ChatMessage msg) {
    if (list->count == list->cap) {
        list->cap = list->cap ? list->cap * 2 : 16;
        list->items = (ChatMessage *)xrealloc(list->items, sizeof(ChatMessage) * (size_t)list->cap);
    }
    list->items[list->count++] = msg;
}

static void write_messages_no_lock(const ChatMessageList *list) {
    FILE *f = fopen(CHATLOG_PATH, "wb");
    if (!f) {
        return;
    }

    for (int i = 0; i < list->count; i++) {
        const ChatMessage *msg = &list->items[i];
        char *source = percent_encode(msg->source);
        char *username = percent_encode(msg->username);
        char *body = percent_encode(msg->body);

        fprintf(
            f,
            "%lld\t%lld\t%lld\t%s\t%s\t%s\n",
            msg->id,
            msg->created_at,
            msg->expires_at,
            source,
            username,
            body
        );

        free(source);
        free(username);
        free(body);
    }

    fclose(f);
}

static int split_line_tabs(char *line, char **parts, int max_parts) {
    int count = 0;
    char *start = line;

    while (count < max_parts) {
        parts[count++] = start;
        char *tab = strchr(start, '\t');
        if (!tab) break;
        *tab = '\0';
        start = tab + 1;
    }

    return count;
}

static ChatMessageList load_messages_no_lock(int rewrite_without_expired) {
    ChatMessageList list;
    msg_list_init(&list);

    FILE *f = fopen(CHATLOG_PATH, "rb");
    if (!f) {
        return list;
    }

    long long current_time = now_seconds();
    int removed_expired = 0;
    char line[8192];

    while (fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }

        if (len == 0) {
            continue;
        }

        char *parts[6] = {0};
        int count = split_line_tabs(line, parts, 6);
        if (count < 6) {
            continue;
        }

        ChatMessage msg;
        memset(&msg, 0, sizeof(msg));
        msg.id = strtoll(parts[0], NULL, 10);
        msg.created_at = strtoll(parts[1], NULL, 10);
        msg.expires_at = strtoll(parts[2], NULL, 10);
        msg.source = url_decode(parts[3]);
        msg.username = url_decode(parts[4]);
        msg.body = url_decode(parts[5]);

        if (msg.expires_at > current_time) {
            msg_list_push_owned(&list, msg);
        } else {
            removed_expired = 1;
            chat_message_free(&msg);
        }
    }

    fclose(f);

    if (rewrite_without_expired && removed_expired) {
        write_messages_no_lock(&list);
    }

    return list;
}

static void cleanup_old_messages(void) {
    mutex_lock(&g_chat_mutex);
    ChatMessageList list = load_messages_no_lock(1);
    msg_list_free(&list);
    mutex_unlock(&g_chat_mutex);
}

static int validate_message(const char *username_in, const char *body_in, char **username_out, char **body_out, char *error, size_t error_size) {
    char *username = trim_copy(username_in && *username_in ? username_in : "anonymous");
    char *body = trim_copy(body_in ? body_in : "");

    if (username[0] == '\0') {
        free(username);
        username = str_dup("anonymous");
    }

    if (body[0] == '\0') {
        snprintf(error, error_size, "Message cannot be empty");
        free(username);
        free(body);
        return 0;
    }

    if (strlen(username) > 40) {
        snprintf(error, error_size, "Username is too long. Maximum is 40 characters.");
        free(username);
        free(body);
        return 0;
    }

    if (strlen(body) > MAX_MESSAGE_BODY_CHARS) {
        snprintf(error, error_size, "Message is too long. Maximum is %d characters.", MAX_MESSAGE_BODY_CHARS);
        free(username);
        free(body);
        return 0;
    }

    *username_out = username;
    *body_out = body;
    return 1;
}

static int save_message(const char *username_in, const char *body_in, const char *source, ChatMessage *saved_out, char *error, size_t error_size) {
    char *username = NULL;
    char *body = NULL;

    if (!validate_message(username_in, body_in, &username, &body, error, error_size)) {
        return 0;
    }

    mutex_lock(&g_chat_mutex);
    ChatMessageList list = load_messages_no_lock(1);

    long long max_id = 0;
    for (int i = 0; i < list.count; i++) {
        if (list.items[i].id > max_id) {
            max_id = list.items[i].id;
        }
    }

    ChatMessage msg;
    msg.id = max_id + 1;
    msg.username = username;
    msg.body = body;
    msg.source = str_dup(source ? source : "api");
    msg.created_at = now_seconds();
    msg.expires_at = msg.created_at + MESSAGE_TTL_SECONDS;

    msg_list_push_owned(&list, chat_message_clone(&msg));
    write_messages_no_lock(&list);
    msg_list_free(&list);
    mutex_unlock(&g_chat_mutex);

    *saved_out = msg;
    return 1;
}

static ChatMessageList get_recent_messages(int limit) {
    if (limit < 1) limit = 50;
    if (limit > MAX_MESSAGES_LIMIT) limit = MAX_MESSAGES_LIMIT;

    mutex_lock(&g_chat_mutex);
    ChatMessageList loaded = load_messages_no_lock(1);
    mutex_unlock(&g_chat_mutex);

    if (loaded.count <= limit) {
        return loaded;
    }

    ChatMessageList recent;
    msg_list_init(&recent);
    int start = loaded.count - limit;
    for (int i = start; i < loaded.count; i++) {
        msg_list_push_owned(&recent, chat_message_clone(&loaded.items[i]));
    }

    msg_list_free(&loaded);
    return recent;
}

static int delete_all_messages(void) {
    mutex_lock(&g_chat_mutex);
    ChatMessageList list = load_messages_no_lock(0);
    int count = list.count;
    msg_list_free(&list);
    FILE *f = fopen(CHATLOG_PATH, "wb");
    if (f) fclose(f);
    mutex_unlock(&g_chat_mutex);
    return count;
}

static char *message_to_json(const ChatMessage *msg) {
    char *username = json_escape(msg->username);
    char *body = json_escape(msg->body);
    char *source = json_escape(msg->source);

    Buffer out;
    buf_init(&out);
    buf_appendf(
        &out,
        "{\"id\":%lld,\"username\":\"%s\",\"body\":\"%s\",\"source\":\"%s\",\"created_at\":%lld,\"expires_at\":%lld}",
        msg->id,
        username,
        body,
        source,
        msg->created_at,
        msg->expires_at
    );

    free(username);
    free(body);
    free(source);
    return buf_steal(&out);
}

static char *messages_to_json_array(const ChatMessageList *list) {
    Buffer out;
    buf_init(&out);
    buf_append(&out, "[");

    for (int i = 0; i < list->count; i++) {
        if (i > 0) buf_append(&out, ",");
        char *item = message_to_json(&list->items[i]);
        buf_append(&out, item);
        free(item);
    }

    buf_append(&out, "]");
    return buf_steal(&out);
}

static char *extract_json_string_field(const char *json, const char *field) {
    if (!json || !field) return str_dup("");

    Buffer pattern;
    buf_init(&pattern);
    buf_appendf(&pattern, "\"%s\"", field);
    char *pattern_text = buf_steal(&pattern);

    const char *key = strstr(json, pattern_text);
    free(pattern_text);
    if (!key) return str_dup("");

    const char *colon = strchr(key, ':');
    if (!colon) return str_dup("");

    const char *quote = strchr(colon + 1, '"');
    if (!quote) return str_dup("");

    Buffer out;
    buf_init(&out);
    int escaping = 0;

    for (const char *p = quote + 1; *p; p++) {
        char c = *p;
        if (escaping) {
            switch (c) {
                case 'n': buf_append_len(&out, "\n", 1); break;
                case 'r': buf_append_len(&out, "\r", 1); break;
                case 't': buf_append_len(&out, "\t", 1); break;
                case 'b': buf_append_len(&out, "\b", 1); break;
                case 'f': buf_append_len(&out, "\f", 1); break;
                case '\\': buf_append_len(&out, "\\", 1); break;
                case '"': buf_append_len(&out, "\"", 1); break;
                default: buf_append_len(&out, &c, 1); break;
            }
            escaping = 0;
        } else if (c == '\\') {
            escaping = 1;
        } else if (c == '"') {
            break;
        } else {
            buf_append_len(&out, &c, 1);
        }
    }

    return buf_steal(&out);
}


static const char *get_env_or_default(const char *name, const char *default_value) {
    const char *value = getenv(name);
    if (value && value[0]) return value;
    return default_value;
}

static char *build_groq_request_json(const char *prompt, const char *system_prompt) {
    const char *model = get_env_or_default("GROQ_MODEL", DEFAULT_GROQ_MODEL);
    const char *system_text = (system_prompt && system_prompt[0])
        ? system_prompt
        : "You are a helpful assistant inside a small web chat. Keep answers clear and practical.";

    char *model_json = json_escape(model);
    char *system_json = json_escape(system_text);
    char *prompt_json = json_escape(prompt ? prompt : "");

    Buffer out;
    buf_init(&out);
    buf_appendf(
        &out,
        "{\"model\":\"%s\",\"messages\":[{\"role\":\"system\",\"content\":\"%s\"},{\"role\":\"user\",\"content\":\"%s\"}],\"temperature\":0.7,\"max_completion_tokens\":512}",
        model_json,
        system_json,
        prompt_json
    );

    free(model_json);
    free(system_json);
    free(prompt_json);
    return buf_steal(&out);
}

static size_t curl_write_to_buffer(char *ptr, size_t size, size_t nmemb, void *userdata) {
    size_t total = size * nmemb;
    Buffer *out = (Buffer *)userdata;
    buf_append_len(out, ptr, total);
    return total;
}

static char *short_error_snippet(const char *text, size_t max_len) {
    if (!text) return str_dup("");
    size_t len = strlen(text);
    if (len > max_len) len = max_len;
    char *out = str_ndup(text, len);
    for (size_t i = 0; out[i]; i++) {
        unsigned char c = (unsigned char)out[i];
        if (c < 32 && out[i] != '\n' && out[i] != '\r' && out[i] != '\t') out[i] = ' ';
    }
    return out;
}

static char *call_groq_chat_completion(const char *prompt, const char *system_prompt, char *error, size_t error_size) {
    const char *api_key = getenv("GROQ_API_KEY");
    if (!api_key || !api_key[0]) {
        snprintf(error, error_size, "Missing GROQ_API_KEY environment variable on the server.");
        return NULL;
    }

    char *request_json = build_groq_request_json(prompt, system_prompt);
    Buffer response;
    buf_init(&response);

    CURL *curl = curl_easy_init();
    if (!curl) {
        free(request_json);
        snprintf(error, error_size, "Could not initialize libcurl.");
        return NULL;
    }

    Buffer auth_header;
    buf_init(&auth_header);
    buf_append(&auth_header, "Authorization: Bearer ");
    buf_append(&auth_header, api_key);
    char *auth_header_text = buf_steal(&auth_header);

    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    headers = curl_slist_append(headers, auth_header_text);

    curl_easy_setopt(curl, CURLOPT_URL, GROQ_API_URL);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request_json);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)strlen(request_json));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_to_buffer);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "c-html-chat-server/1.0");

    CURLcode result = curl_easy_perform(curl);
    long http_status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_status);

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    free(auth_header_text);
    free(request_json);

    if (result != CURLE_OK) {
        snprintf(error, error_size, "Groq request failed: %s", curl_easy_strerror(result));
        buf_free(&response);
        return NULL;
    }

    if (http_status < 200 || http_status >= 300) {
        char *snippet = short_error_snippet(response.data ? response.data : "", 300);
        snprintf(error, error_size, "Groq returned HTTP %ld: %s", http_status, snippet);
        free(snippet);
        buf_free(&response);
        return NULL;
    }

    char *reply = extract_json_string_field(response.data ? response.data : "", "content");
    if (!reply || !reply[0]) {
        free(reply);
        char *snippet = short_error_snippet(response.data ? response.data : "", 300);
        snprintf(error, error_size, "Could not parse Groq response content. Response started with: %s", snippet);
        free(snippet);
        buf_free(&response);
        return NULL;
    }

    buf_free(&response);
    return reply;
}

typedef struct {
    char method[16];
    char version[16];
    char *target;
    char *path;
    char *query;
    KVArray headers;
    KVArray query_params;
    KVArray cookies;
    char *body;
    size_t body_len;
    int body_too_large;
} HttpRequest;

static void http_request_init(HttpRequest *req) {
    memset(req, 0, sizeof(*req));
    kv_init(&req->headers);
    kv_init(&req->query_params);
    kv_init(&req->cookies);
}

static void http_request_free(HttpRequest *req) {
    free(req->target);
    free(req->path);
    free(req->query);
    free(req->body);
    kv_free(&req->headers);
    kv_free(&req->query_params);
    kv_free(&req->cookies);
}

static long find_header_end(const char *data, size_t len) {
    if (len < 4) return -1;
    for (size_t i = 0; i + 3 < len; i++) {
        if (data[i] == '\r' && data[i + 1] == '\n' && data[i + 2] == '\r' && data[i + 3] == '\n') {
            return (long)i;
        }
    }
    return -1;
}

static int parse_http_request(socket_t sock, HttpRequest *req) {
    Buffer buffer;
    buf_init(&buffer);
    char temp[4096];
    long header_end = -1;

    while ((header_end = find_header_end(buffer.data ? buffer.data : "", buffer.len)) < 0) {
        int received = recv(sock, temp, sizeof(temp), 0);
        if (received <= 0) {
            buf_free(&buffer);
            return 0;
        }

        buf_append_len(&buffer, temp, (size_t)received);

        if (buffer.len > 64u * 1024u) {
            buf_free(&buffer);
            return 0;
        }
    }

    size_t header_len = (size_t)header_end;
    char *header_text = str_ndup(buffer.data, header_len);
    size_t body_start = header_len + 4;
    size_t already_body = buffer.len > body_start ? buffer.len - body_start : 0;

    char *line_start = header_text;
    char *line_end = strstr(line_start, "\r\n");
    if (line_end) *line_end = '\0';

    char target_temp[4096] = {0};
    if (sscanf(line_start, "%15s %4095s %15s", req->method, target_temp, req->version) != 3) {
        free(header_text);
        buf_free(&buffer);
        return 0;
    }

    req->target = str_dup(target_temp);
    char *question = strchr(target_temp, '?');
    if (question) {
        *question = '\0';
        req->path = str_dup(target_temp);
        req->query = str_dup(question + 1);
    } else {
        req->path = str_dup(target_temp);
        req->query = str_dup("");
    }
    parse_key_value_string(req->query, &req->query_params);

    if (line_end) {
        line_start = line_end + 2;
    } else {
        line_start = header_text + strlen(header_text);
    }

    while (*line_start) {
        line_end = strstr(line_start, "\r\n");
        if (line_end) *line_end = '\0';

        char *colon = strchr(line_start, ':');
        if (colon) {
            *colon = '\0';
            char *key = trim_copy(line_start);
            char *value = trim_copy(colon + 1);
            lowercase_inplace(key);
            kv_add_owned(&req->headers, key, value);
        }

        if (!line_end) break;
        line_start = line_end + 2;
    }

    const char *cookie = kv_get(&req->headers, "cookie");
    if (cookie) {
        parse_cookies(cookie, &req->cookies);
    }

    size_t content_length = 0;
    const char *content_length_header = kv_get(&req->headers, "content-length");
    if (content_length_header) {
        content_length = (size_t)strtoull(content_length_header, NULL, 10);
    }

    if (content_length > MAX_HTTP_BODY_BYTES) {
        req->body_too_large = 1;
        req->body = str_dup("");
        req->body_len = 0;
        free(header_text);
        buf_free(&buffer);
        return 1;
    }

    req->body = (char *)xmalloc(content_length + 1);
    req->body_len = content_length;

    size_t copied = already_body < content_length ? already_body : content_length;
    if (copied > 0) {
        memcpy(req->body, buffer.data + body_start, copied);
    }

    while (copied < content_length) {
        size_t remaining = content_length - copied;
        int chunk = remaining > sizeof(temp) ? (int)sizeof(temp) : (int)remaining;
        int received = recv(sock, temp, chunk, 0);
        if (received <= 0) {
            free(header_text);
            buf_free(&buffer);
            return 0;
        }
        memcpy(req->body + copied, temp, (size_t)received);
        copied += (size_t)received;
    }

    req->body[content_length] = '\0';

    free(header_text);
    buf_free(&buffer);
    return 1;
}

static const char *status_text(int status) {
    switch (status) {
        case 200: return "OK";
        case 201: return "Created";
        case 204: return "No Content";
        case 400: return "Bad Request";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 413: return "Payload Too Large";
        case 500: return "Internal Server Error";
        case 502: return "Bad Gateway";
        default: return "OK";
    }
}

static void send_response(socket_t sock, int status, const char *content_type, const char *body, size_t body_len, const char *extra_headers) {
    Buffer header;
    buf_init(&header);

    if (!content_type) content_type = "text/plain; charset=utf-8";
    if (!body) {
        body = "";
        body_len = 0;
    }

    buf_appendf(&header, "HTTP/1.1 %d %s\r\n", status, status_text(status));
    buf_appendf(&header, "Content-Type: %s\r\n", content_type);
    buf_appendf(&header, "Content-Length: %llu\r\n", (unsigned long long)body_len);
    buf_append(&header, "Connection: close\r\n");
    buf_append(&header, "X-Content-Type-Options: nosniff\r\n");
    if (extra_headers && *extra_headers) {
        buf_append(&header, extra_headers);
    }
    buf_append(&header, "\r\n");

    send_all(sock, header.data, header.len);
    if (body_len > 0) {
        send_all(sock, body, body_len);
    }

    buf_free(&header);
}

static void send_text(socket_t sock, int status, const char *text) {
    send_response(sock, status, "text/plain; charset=utf-8", text, strlen(text), NULL);
}

static void send_json(socket_t sock, int status, const char *json) {
    send_response(sock, status, "application/json; charset=utf-8", json, strlen(json), NULL);
}

static void send_json_error(socket_t sock, int status, const char *message) {
    char *escaped = json_escape(message);
    Buffer out;
    buf_init(&out);
    buf_appendf(&out, "{\"error\":\"%s\"}", escaped);
    char *body = buf_steal(&out);
    send_json(sock, status, body);
    free(escaped);
    free(body);
}

static uint32_t rotate_left32(uint32_t value, uint32_t bits) {
    return (value << bits) | (value >> (32u - bits));
}

static void sha1_digest(const unsigned char *input, size_t input_len, unsigned char digest[20]) {
    uint64_t bit_length = (uint64_t)input_len * 8u;
    size_t padded_len = input_len + 1u;
    while ((padded_len % 64u) != 56u) {
        padded_len++;
    }
    padded_len += 8u;

    unsigned char *data = (unsigned char *)xmalloc(padded_len);
    memcpy(data, input, input_len);
    data[input_len] = 0x80u;
    memset(data + input_len + 1u, 0, padded_len - input_len - 1u);

    for (int i = 0; i < 8; i++) {
        data[padded_len - 1u - (size_t)i] = (unsigned char)((bit_length >> (8u * (unsigned int)i)) & 0xffu);
    }

    uint32_t h0 = 0x67452301u;
    uint32_t h1 = 0xEFCDAB89u;
    uint32_t h2 = 0x98BADCFEu;
    uint32_t h3 = 0x10325476u;
    uint32_t h4 = 0xC3D2E1F0u;

    for (size_t chunk = 0; chunk < padded_len; chunk += 64u) {
        uint32_t w[80];

        for (int i = 0; i < 16; i++) {
            size_t j = chunk + (size_t)i * 4u;
            w[i] = ((uint32_t)data[j] << 24)
                 | ((uint32_t)data[j + 1] << 16)
                 | ((uint32_t)data[j + 2] << 8)
                 | (uint32_t)data[j + 3];
        }

        for (int i = 16; i < 80; i++) {
            w[i] = rotate_left32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        }

        uint32_t a = h0;
        uint32_t b = h1;
        uint32_t c = h2;
        uint32_t d = h3;
        uint32_t e = h4;

        for (int i = 0; i < 80; i++) {
            uint32_t f;
            uint32_t k;

            if (i < 20) {
                f = (b & c) | ((~b) & d);
                k = 0x5A827999u;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1u;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDCu;
            } else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6u;
            }

            uint32_t temp = rotate_left32(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = rotate_left32(b, 30);
            b = a;
            a = temp;
        }

        h0 += a;
        h1 += b;
        h2 += c;
        h3 += d;
        h4 += e;
    }

    uint32_t hashes[5] = {h0, h1, h2, h3, h4};
    for (int i = 0; i < 5; i++) {
        digest[(size_t)i * 4u] = (unsigned char)((hashes[i] >> 24) & 0xffu);
        digest[(size_t)i * 4u + 1u] = (unsigned char)((hashes[i] >> 16) & 0xffu);
        digest[(size_t)i * 4u + 2u] = (unsigned char)((hashes[i] >> 8) & 0xffu);
        digest[(size_t)i * 4u + 3u] = (unsigned char)(hashes[i] & 0xffu);
    }

    free(data);
}

static char *base64_encode(const unsigned char *data, size_t length) {
    static const char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    Buffer out;
    buf_init(&out);

    for (size_t i = 0; i < length; i += 3u) {
        uint32_t value = (uint32_t)data[i] << 16;
        int has2 = i + 1u < length;
        int has3 = i + 2u < length;
        if (has2) value |= (uint32_t)data[i + 1u] << 8;
        if (has3) value |= (uint32_t)data[i + 2u];

        char chunk[4];
        chunk[0] = table[(value >> 18) & 0x3fu];
        chunk[1] = table[(value >> 12) & 0x3fu];
        chunk[2] = has2 ? table[(value >> 6) & 0x3fu] : '=';
        chunk[3] = has3 ? table[value & 0x3fu] : '=';
        buf_append_len(&out, chunk, 4);
    }

    return buf_steal(&out);
}

static char *websocket_accept_key(const char *key) {
    const char *guid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    Buffer joined;
    buf_init(&joined);
    buf_append(&joined, key ? key : "");
    buf_append(&joined, guid);

    unsigned char digest[20];
    sha1_digest((const unsigned char *)joined.data, joined.len, digest);
    buf_free(&joined);

    return base64_encode(digest, sizeof(digest));
}

static int send_websocket_text(socket_t sock, const char *payload) {
    if (!payload) payload = "";
    size_t payload_len = strlen(payload);
    unsigned char header[10];
    size_t header_len = 0;

    header[header_len++] = 0x81u;

    if (payload_len < 126u) {
        header[header_len++] = (unsigned char)payload_len;
    } else if (payload_len <= 65535u) {
        header[header_len++] = 126u;
        header[header_len++] = (unsigned char)((payload_len >> 8) & 0xffu);
        header[header_len++] = (unsigned char)(payload_len & 0xffu);
    } else {
        header[header_len++] = 127u;
        uint64_t length = (uint64_t)payload_len;
        for (int i = 7; i >= 0; i--) {
            header[header_len++] = (unsigned char)((length >> ((unsigned int)i * 8u)) & 0xffu);
        }
    }

    mutex_lock(&g_ws_send_mutex);
    int ok = send_all(sock, header, header_len) && send_all(sock, payload, payload_len);
    mutex_unlock(&g_ws_send_mutex);
    return ok;
}

static int send_websocket_close(socket_t sock) {
    unsigned char frame[2] = {0x88u, 0x00u};
    mutex_lock(&g_ws_send_mutex);
    int ok = send_all(sock, frame, sizeof(frame));
    mutex_unlock(&g_ws_send_mutex);
    return ok;
}

typedef struct {
    unsigned char opcode;
    char *payload;
    size_t payload_len;
} WebSocketFrame;

static void websocket_frame_free(WebSocketFrame *frame) {
    free(frame->payload);
    frame->payload = NULL;
    frame->payload_len = 0;
}

static int read_websocket_frame(socket_t sock, WebSocketFrame *frame) {
    memset(frame, 0, sizeof(*frame));
    unsigned char header[2];
    if (!recv_exact(sock, header, 2)) {
        return 0;
    }

    frame->opcode = (unsigned char)(header[0] & 0x0fu);
    int masked = (header[1] & 0x80u) != 0;
    uint64_t payload_length = (uint64_t)(header[1] & 0x7fu);

    if (payload_length == 126u) {
        unsigned char ext[2];
        if (!recv_exact(sock, ext, 2)) return 0;
        payload_length = ((uint64_t)ext[0] << 8) | (uint64_t)ext[1];
    } else if (payload_length == 127u) {
        unsigned char ext[8];
        if (!recv_exact(sock, ext, 8)) return 0;
        payload_length = 0;
        for (int i = 0; i < 8; i++) {
            payload_length = (payload_length << 8) | (uint64_t)ext[i];
        }
    }

    if (payload_length > MAX_WEBSOCKET_PAYLOAD_BYTES) {
        return 0;
    }

    unsigned char mask[4] = {0, 0, 0, 0};
    if (masked) {
        if (!recv_exact(sock, mask, 4)) return 0;
    }

    frame->payload = (char *)xmalloc((size_t)payload_length + 1u);
    frame->payload_len = (size_t)payload_length;

    if (payload_length > 0) {
        if (!recv_exact(sock, (unsigned char *)frame->payload, (size_t)payload_length)) {
            websocket_frame_free(frame);
            return 0;
        }
    }

    if (masked) {
        for (size_t i = 0; i < frame->payload_len; i++) {
            frame->payload[i] = (char)((unsigned char)frame->payload[i] ^ mask[i % 4u]);
        }
    }

    frame->payload[frame->payload_len] = '\0';
    return 1;
}

static void add_websocket_client(socket_t sock) {
    mutex_lock(&g_ws_mutex);
    if (g_websocket_client_count < MAX_WEBSOCKET_CLIENTS) {
        g_websocket_clients[g_websocket_client_count++] = sock;
    }
    mutex_unlock(&g_ws_mutex);
}

static void remove_websocket_client(socket_t sock) {
    mutex_lock(&g_ws_mutex);
    for (int i = 0; i < g_websocket_client_count; i++) {
        if (g_websocket_clients[i] == sock) {
            g_websocket_clients[i] = g_websocket_clients[g_websocket_client_count - 1];
            g_websocket_client_count--;
            break;
        }
    }
    mutex_unlock(&g_ws_mutex);
}

static void broadcast_websocket_json(const char *data) {
    socket_t clients[MAX_WEBSOCKET_CLIENTS];
    int count = 0;

    mutex_lock(&g_ws_mutex);
    count = g_websocket_client_count;
    for (int i = 0; i < count; i++) {
        clients[i] = g_websocket_clients[i];
    }
    mutex_unlock(&g_ws_mutex);

    for (int i = 0; i < count; i++) {
        if (!send_websocket_text(clients[i], data)) {
            remove_websocket_client(clients[i]);
        }
    }
}

static int is_websocket_upgrade(const HttpRequest *req) {
    const char *upgrade = kv_get(&req->headers, "upgrade");
    const char *connection = kv_get(&req->headers, "connection");
    if (!upgrade || !connection) return 0;

    char *upgrade_lower = str_dup(upgrade);
    char *connection_lower = str_dup(connection);
    lowercase_inplace(upgrade_lower);
    lowercase_inplace(connection_lower);

    int ok = strcmp(upgrade_lower, "websocket") == 0 && strstr(connection_lower, "upgrade") != NULL;

    free(upgrade_lower);
    free(connection_lower);
    return ok;
}

static void handle_websocket(socket_t sock, const HttpRequest *req) {
    const char *key = kv_get(&req->headers, "sec-websocket-key");
    if (!key) {
        send_json_error(sock, 400, "Missing WebSocket key");
        close_socket(sock);
        return;
    }

    char *accept_key = websocket_accept_key(key);
    Buffer response;
    buf_init(&response);
    buf_append(&response, "HTTP/1.1 101 Switching Protocols\r\n");
    buf_append(&response, "Upgrade: websocket\r\n");
    buf_append(&response, "Connection: Upgrade\r\n");
    buf_appendf(&response, "Sec-WebSocket-Accept: %s\r\n", accept_key);
    buf_append(&response, "\r\n");

    free(accept_key);

    if (!send_all(sock, response.data, response.len)) {
        buf_free(&response);
        close_socket(sock);
        return;
    }
    buf_free(&response);

    add_websocket_client(sock);

    const char *raw_username = kv_get(&req->query_params, "username");
    char *username = trim_copy(raw_username && *raw_username ? raw_username : "websocket-user");
    if (username[0] == '\0') {
        free(username);
        username = str_dup("websocket-user");
    }

    send_websocket_text(sock, "{\"type\":\"connected\",\"message\":\"Connected to C WebSocket server.\"}");

    ChatMessageList history = get_recent_messages(50);
    char *history_array = messages_to_json_array(&history);
    Buffer history_json;
    buf_init(&history_json);
    buf_appendf(&history_json, "{\"type\":\"history\",\"messages\":%s,\"ttl_seconds\":%lld}", history_array, MESSAGE_TTL_SECONDS);
    char *history_text = buf_steal(&history_json);
    send_websocket_text(sock, history_text);
    free(history_text);
    free(history_array);
    msg_list_free(&history);

    for (;;) {
        WebSocketFrame frame;
        if (!read_websocket_frame(sock, &frame)) {
            break;
        }

        if (frame.opcode == 0x8u) {
            send_websocket_close(sock);
            websocket_frame_free(&frame);
            break;
        }

        if (frame.opcode == 0x9u) {
            websocket_frame_free(&frame);
            continue;
        }

        if (frame.opcode != 0x1u) {
            websocket_frame_free(&frame);
            continue;
        }

        ChatMessage saved;
        char error[256] = {0};
        if (save_message(username, frame.payload, "websocket", &saved, error, sizeof(error))) {
            char *saved_json = message_to_json(&saved);
            Buffer event;
            buf_init(&event);
            buf_appendf(&event, "{\"type\":\"message\",\"message\":%s}", saved_json);
            char *event_text = buf_steal(&event);
            broadcast_websocket_json(event_text);
            free(event_text);
            free(saved_json);
            chat_message_free(&saved);
        } else {
            char *escaped = json_escape(error);
            Buffer event;
            buf_init(&event);
            buf_appendf(&event, "{\"type\":\"error\",\"detail\":\"%s\"}", escaped);
            char *event_text = buf_steal(&event);
            send_websocket_text(sock, event_text);
            free(event_text);
            free(escaped);
        }

        websocket_frame_free(&frame);
    }

    free(username);
    remove_websocket_client(sock);
    close_socket(sock);
}

static void handle_llm_request(socket_t sock, const HttpRequest *req) {
    char *username = NULL;
    char *prompt = NULL;
    char *system_prompt = NULL;

    const char *content_type = kv_get(&req->headers, "content-type");
    if (content_type && strstr(content_type, "application/json")) {
        username = extract_json_string_field(req->body, "username");
        prompt = extract_json_string_field(req->body, "prompt");
        system_prompt = extract_json_string_field(req->body, "system");
    } else {
        KVArray form;
        kv_init(&form);
        parse_key_value_string(req->body, &form);
        username = str_dup(kv_get(&form, "username") ? kv_get(&form, "username") : "anonymous");
        prompt = str_dup(kv_get(&form, "prompt") ? kv_get(&form, "prompt") : "");
        system_prompt = str_dup(kv_get(&form, "system") ? kv_get(&form, "system") : "");
        kv_free(&form);
    }

    char *trimmed_prompt = trim_copy(prompt ? prompt : "");
    free(prompt);
    prompt = trimmed_prompt;

    if (!username || !username[0]) {
        free(username);
        username = str_dup("anonymous");
    }

    if (!prompt[0]) {
        send_json_error(sock, 400, "Prompt cannot be empty");
        free(username);
        free(prompt);
        free(system_prompt);
        return;
    }

    if (strlen(prompt) > MAX_LLM_PROMPT_CHARS) {
        send_json_error(sock, 400, "Prompt is too long. Maximum is 6000 characters.");
        free(username);
        free(prompt);
        free(system_prompt);
        return;
    }

    ChatMessage user_saved;
    char error[1024] = {0};
    if (!save_message(username, prompt, "llm-user", &user_saved, error, sizeof(error))) {
        send_json_error(sock, 400, error);
        free(username);
        free(prompt);
        free(system_prompt);
        return;
    }

    char *user_json = message_to_json(&user_saved);
    Buffer user_event;
    buf_init(&user_event);
    buf_appendf(&user_event, "{\"type\":\"message\",\"message\":%s}", user_json);
    char *user_event_text = buf_steal(&user_event);
    broadcast_websocket_json(user_event_text);
    free(user_event_text);

    char *reply = call_groq_chat_completion(prompt, system_prompt, error, sizeof(error));
    if (!reply) {
        char *escaped_error = json_escape(error);
        Buffer out;
        buf_init(&out);
        buf_appendf(&out, "{\"ok\":false,\"detail\":\"%s\",\"user_message\":%s}", escaped_error, user_json);
        char *body = buf_steal(&out);
        send_json(sock, 502, body);
        free(body);
        free(escaped_error);
        free(user_json);
        chat_message_free(&user_saved);
        free(username);
        free(prompt);
        free(system_prompt);
        return;
    }

    ChatMessage assistant_saved;
    if (!save_message("Groq", reply, "groq-llm", &assistant_saved, error, sizeof(error))) {
        char *reply_json = json_escape(reply);
        char *escaped_error = json_escape(error);
        Buffer out;
        buf_init(&out);
        buf_appendf(
            &out,
            "{\"ok\":true,\"assistant_saved\":false,\"model\":\"%s\",\"reply\":\"%s\",\"save_error\":\"%s\",\"user_message\":%s}",
            get_env_or_default("GROQ_MODEL", DEFAULT_GROQ_MODEL),
            reply_json,
            escaped_error,
            user_json
        );
        char *body = buf_steal(&out);
        send_json(sock, 200, body);
        free(body);
        free(reply_json);
        free(escaped_error);
        free(user_json);
        chat_message_free(&user_saved);
        free(reply);
        free(username);
        free(prompt);
        free(system_prompt);
        return;
    }

    char *assistant_json = message_to_json(&assistant_saved);
    Buffer assistant_event;
    buf_init(&assistant_event);
    buf_appendf(&assistant_event, "{\"type\":\"message\",\"message\":%s}", assistant_json);
    char *assistant_event_text = buf_steal(&assistant_event);
    broadcast_websocket_json(assistant_event_text);
    free(assistant_event_text);

    char *reply_json = json_escape(reply);
    char *model_json = json_escape(get_env_or_default("GROQ_MODEL", DEFAULT_GROQ_MODEL));
    Buffer out;
    buf_init(&out);
    buf_appendf(
        &out,
        "{\"ok\":true,\"model\":\"%s\",\"reply\":\"%s\",\"user_message\":%s,\"assistant_message\":%s}",
        model_json,
        reply_json,
        user_json,
        assistant_json
    );
    char *body = buf_steal(&out);
    send_json(sock, 200, body);

    free(body);
    free(model_json);
    free(reply_json);
    free(assistant_json);
    free(user_json);
    chat_message_free(&assistant_saved);
    chat_message_free(&user_saved);
    free(reply);
    free(username);
    free(prompt);
    free(system_prompt);
}

static void handle_request(socket_t sock, const HttpRequest *req) {
    if (req->body_too_large) {
        send_json_error(sock, 413, "Request body is too large");
        return;
    }

    if (strcmp(req->method, "GET") == 0 && strcmp(req->path, "/") == 0) {
        size_t html_len = 0;
        char *html = read_text_file("templates/index.html", &html_len);
        if (!html) {
            send_text(sock, 500, "Missing templates/index.html");
            return;
        }

        int visits = 0;
        const char *visits_cookie = kv_get(&req->cookies, "visits");
        if (visits_cookie) {
            visits = atoi(visits_cookie);
        }
        visits++;

        char visits_text[32];
        char ttl_text[32];
        snprintf(visits_text, sizeof(visits_text), "%d", visits);
        snprintf(ttl_text, sizeof(ttl_text), "%lld", MESSAGE_TTL_SECONDS);

        char *step1 = replace_all(html, "{{ title }}", "C HTML Chat Server");
        char *step2 = replace_all(step1, "{{ visits }}", visits_text);
        char *final_html = replace_all(step2, "{{ message_ttl_seconds }}", ttl_text);
        free(html);
        free(step1);
        free(step2);

        Buffer extra;
        buf_init(&extra);
        buf_appendf(&extra, "Set-Cookie: visits=%d; Path=/; SameSite=Lax\r\n", visits);
        char *extra_headers = buf_steal(&extra);

        send_response(sock, 200, "text/html; charset=utf-8", final_html, strlen(final_html), extra_headers);
        free(extra_headers);
        free(final_html);
        return;
    }

    if (strcmp(req->method, "GET") == 0 && strcmp(req->path, "/static/styles.css") == 0) {
        size_t len = 0;
        char *body = read_text_file("static/styles.css", &len);
        if (!body) {
            send_json_error(sock, 404, "Missing static/styles.css");
            return;
        }
        send_response(sock, 200, "text/css; charset=utf-8", body, len, NULL);
        free(body);
        return;
    }

    if (strcmp(req->method, "GET") == 0 && strcmp(req->path, "/static/app.js") == 0) {
        size_t len = 0;
        char *body = read_text_file("static/app.js", &len);
        if (!body) {
            send_json_error(sock, 404, "Missing static/app.js");
            return;
        }
        send_response(sock, 200, "application/javascript; charset=utf-8", body, len, NULL);
        free(body);
        return;
    }

    if (strcmp(req->method, "GET") == 0 && strcmp(req->path, "/api/health") == 0) {
        send_json(sock, 200, "{\"status\":\"ok\",\"message\":\"C server is running\"}");
        return;
    }

    if (strcmp(req->method, "GET") == 0 && strcmp(req->path, "/api/session") == 0) {
        int visits = 0;
        const char *visits_cookie = kv_get(&req->cookies, "visits");
        if (visits_cookie) visits = atoi(visits_cookie);

        Buffer out;
        buf_init(&out);
        buf_appendf(&out, "{\"visits\":%d}", visits);
        char *body = buf_steal(&out);
        send_json(sock, 200, body);
        free(body);
        return;
    }

    if (strcmp(req->method, "POST") == 0 && strcmp(req->path, "/api/contact") == 0) {
        KVArray form;
        kv_init(&form);
        parse_key_value_string(req->body, &form);
        const char *name = kv_get(&form, "name");
        const char *message = kv_get(&form, "message");
        char *name_json = json_escape(name ? name : "");
        char *message_json = json_escape(message ? message : "");

        Buffer out;
        buf_init(&out);
        buf_appendf(&out, "{\"received\":true,\"name\":\"%s\",\"message\":\"%s\"}", name_json, message_json);
        char *body = buf_steal(&out);
        send_json(sock, 200, body);

        free(body);
        free(name_json);
        free(message_json);
        kv_free(&form);
        return;
    }

    if (strcmp(req->method, "POST") == 0 && strcmp(req->path, "/api/upload") == 0) {
        char *filename = NULL;
        size_t file_size = 0;
        const char *content_type = kv_get(&req->headers, "content-type");
        if (!save_first_multipart_file(content_type, req->body, req->body_len, &filename, &file_size)) {
            send_json_error(sock, 400, "No upload file found. Send multipart/form-data with a file field.");
            return;
        }

        char *escaped = json_escape(filename);
        Buffer out;
        buf_init(&out);
        buf_appendf(&out, "{\"uploaded\":true,\"filename\":\"%s\",\"size_bytes\":%llu}", escaped, (unsigned long long)file_size);
        char *body = buf_steal(&out);
        send_json(sock, 200, body);

        free(body);
        free(escaped);
        free(filename);
        return;
    }

    if (strcmp(req->method, "POST") == 0 && strcmp(req->path, "/api/llm") == 0) {
        handle_llm_request(sock, req);
        return;
    }

    if (strcmp(req->method, "POST") == 0 && strcmp(req->path, "/api/messages") == 0) {
        KVArray form;
        kv_init(&form);
        parse_key_value_string(req->body, &form);
        const char *username = kv_get(&form, "username");
        const char *message = kv_get(&form, "message");

        ChatMessage saved;
        char error[256] = {0};
        if (!save_message(username ? username : "anonymous", message ? message : "", "api", &saved, error, sizeof(error))) {
            char *escaped = json_escape(error);
            Buffer out;
            buf_init(&out);
            buf_appendf(&out, "{\"detail\":\"%s\"}", escaped);
            char *body = buf_steal(&out);
            send_json(sock, 400, body);
            free(body);
            free(escaped);
            kv_free(&form);
            return;
        }

        char *saved_json = message_to_json(&saved);
        Buffer event;
        buf_init(&event);
        buf_appendf(&event, "{\"type\":\"message\",\"message\":%s}", saved_json);
        char *event_text = buf_steal(&event);
        broadcast_websocket_json(event_text);

        Buffer out;
        buf_init(&out);
        buf_appendf(&out, "{\"sent\":true,\"message\":%s}", saved_json);
        char *body = buf_steal(&out);
        send_json(sock, 200, body);

        free(body);
        free(event_text);
        free(saved_json);
        chat_message_free(&saved);
        kv_free(&form);
        return;
    }

    if (strcmp(req->method, "POST") == 0 && strcmp(req->path, "/api/messages/json") == 0) {
        char *username = extract_json_string_field(req->body, "username");
        char *message = extract_json_string_field(req->body, "message");

        ChatMessage saved;
        char error[256] = {0};
        if (!save_message(username[0] ? username : "anonymous", message, "json-api", &saved, error, sizeof(error))) {
            char *escaped = json_escape(error);
            Buffer out;
            buf_init(&out);
            buf_appendf(&out, "{\"detail\":\"%s\"}", escaped);
            char *body = buf_steal(&out);
            send_json(sock, 400, body);
            free(body);
            free(escaped);
            free(username);
            free(message);
            return;
        }

        char *saved_json = message_to_json(&saved);
        Buffer event;
        buf_init(&event);
        buf_appendf(&event, "{\"type\":\"message\",\"message\":%s}", saved_json);
        char *event_text = buf_steal(&event);
        broadcast_websocket_json(event_text);

        Buffer out;
        buf_init(&out);
        buf_appendf(&out, "{\"sent\":true,\"message\":%s}", saved_json);
        char *body = buf_steal(&out);
        send_json(sock, 200, body);

        free(body);
        free(event_text);
        free(saved_json);
        chat_message_free(&saved);
        free(username);
        free(message);
        return;
    }

    if (strcmp(req->method, "GET") == 0 && strcmp(req->path, "/api/messages") == 0) {
        int limit = 50;
        const char *limit_param = kv_get(&req->query_params, "limit");
        if (limit_param) limit = atoi(limit_param);

        ChatMessageList list = get_recent_messages(limit);
        char *array = messages_to_json_array(&list);
        Buffer out;
        buf_init(&out);
        buf_appendf(&out, "{\"messages\":%s,\"ttl_seconds\":%lld}", array, MESSAGE_TTL_SECONDS);
        char *body = buf_steal(&out);
        send_json(sock, 200, body);

        free(body);
        free(array);
        msg_list_free(&list);
        return;
    }

    if (strcmp(req->method, "DELETE") == 0 && strcmp(req->path, "/api/messages/expired") == 0) {
        cleanup_old_messages();
        send_json(sock, 200, "{\"deleted_expired\":true}");
        return;
    }

    if (strcmp(req->method, "DELETE") == 0 && strcmp(req->path, "/api/messages") == 0) {
        int deleted_count = delete_all_messages();
        Buffer event;
        buf_init(&event);
        buf_appendf(&event, "{\"type\":\"chat_cleared\",\"deleted_count\":%d}", deleted_count);
        char *event_text = buf_steal(&event);
        broadcast_websocket_json(event_text);

        Buffer out;
        buf_init(&out);
        buf_appendf(&out, "{\"deleted_all\":true,\"deleted_count\":%d}", deleted_count);
        char *body = buf_steal(&out);
        send_json(sock, 200, body);

        free(body);
        free(event_text);
        return;
    }

    send_json_error(sock, 404, "Not found");
}

static void handle_client(socket_t client_sock) {
    HttpRequest req;
    http_request_init(&req);

    if (!parse_http_request(client_sock, &req)) {
        http_request_free(&req);
        close_socket(client_sock);
        return;
    }

    if (strcmp(req.method, "GET") == 0 && strcmp(req.path, "/ws") == 0 && is_websocket_upgrade(&req)) {
        handle_websocket(client_sock, &req);
        http_request_free(&req);
        return;
    }

    handle_request(client_sock, &req);
    http_request_free(&req);
    close_socket(client_sock);
}

#ifdef _WIN32
static DWORD WINAPI client_thread_proc(LPVOID arg) {
    socket_t client_sock = *(socket_t *)arg;
    free(arg);
    handle_client(client_sock);
    return 0;
}

static DWORD WINAPI cleanup_thread_proc(LPVOID arg) {
    (void)arg;
    for (;;) {
        cleanup_old_messages();
        sleep_seconds(CLEANUP_EVERY_SECONDS);
    }
    return 0;
}
#else
static void *client_thread_proc(void *arg) {
    socket_t client_sock = *(socket_t *)arg;
    free(arg);
    handle_client(client_sock);
    return NULL;
}

static void *cleanup_thread_proc(void *arg) {
    (void)arg;
    for (;;) {
        cleanup_old_messages();
        sleep_seconds(CLEANUP_EVERY_SECONDS);
    }
    return NULL;
}
#endif

static void start_client_thread(socket_t client_sock) {
    socket_t *arg = (socket_t *)xmalloc(sizeof(socket_t));
    *arg = client_sock;

#ifdef _WIN32
    HANDLE thread = CreateThread(NULL, 0, client_thread_proc, arg, 0, NULL);
    if (thread) {
        CloseHandle(thread);
    } else {
        free(arg);
        close_socket(client_sock);
    }
#else
    pthread_t thread;
    if (pthread_create(&thread, NULL, client_thread_proc, arg) == 0) {
        pthread_detach(thread);
    } else {
        free(arg);
        close_socket(client_sock);
    }
#endif
}

static void start_cleanup_thread(void) {
#ifdef _WIN32
    HANDLE thread = CreateThread(NULL, 0, cleanup_thread_proc, NULL, 0, NULL);
    if (thread) CloseHandle(thread);
#else
    pthread_t thread;
    if (pthread_create(&thread, NULL, cleanup_thread_proc, NULL) == 0) {
        pthread_detach(thread);
    }
#endif
}

int main(void) {
#ifdef _WIN32
    WSADATA wsa_data;
    if (WSAStartup(MAKEWORD(2, 2), &wsa_data) != 0) {
        fprintf(stderr, "WSAStartup failed\n");
        return 1;
    }
#else
    signal(SIGPIPE, SIG_IGN);
#endif

    if (curl_global_init(CURL_GLOBAL_DEFAULT) != 0) {
        fprintf(stderr, "curl_global_init failed\n");
#ifdef _WIN32
        WSACleanup();
#endif
        return 1;
    }

    mutex_init(&g_chat_mutex);
    mutex_init(&g_ws_mutex);
    mutex_init(&g_ws_send_mutex);

    make_dir(DATA_DIR);
    make_dir(UPLOAD_DIR);

    socket_t server_sock = socket(AF_INET, SOCK_STREAM, 0);
    if (server_sock == INVALID_SOCKET_VALUE) {
        fprintf(stderr, "Could not create server socket\n");
#ifdef _WIN32
        WSACleanup();
#endif
        return 1;
    }

    int opt = 1;
#ifdef _WIN32
    setsockopt(server_sock, SOL_SOCKET, SO_REUSEADDR, (const char *)&opt, sizeof(opt));
#else
    setsockopt(server_sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
#endif

    struct sockaddr_in server_addr;
    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family = AF_INET;
    server_addr.sin_addr.s_addr = INADDR_ANY;
    server_addr.sin_port = htons(SERVER_PORT);

    if (bind(server_sock, (struct sockaddr *)&server_addr, sizeof(server_addr)) < 0) {
        fprintf(stderr, "Bind failed. Is port %d already in use?\n", SERVER_PORT);
        close_socket(server_sock);
#ifdef _WIN32
        WSACleanup();
#endif
        return 1;
    }

    if (listen(server_sock, 64) < 0) {
        fprintf(stderr, "Listen failed\n");
        close_socket(server_sock);
#ifdef _WIN32
        WSACleanup();
#endif
        return 1;
    }

    start_cleanup_thread();

    printf("C HTML chat server running at http://127.0.0.1:%d\n", SERVER_PORT);
    printf("Press Ctrl+C to stop.\n");

    for (;;) {
        struct sockaddr_in client_addr;
        memset(&client_addr, 0, sizeof(client_addr));
#ifdef _WIN32
        int client_len = sizeof(client_addr);
#else
        socklen_t client_len = sizeof(client_addr);
#endif
        socket_t client_sock = accept(server_sock, (struct sockaddr *)&client_addr, &client_len);
        if (client_sock == INVALID_SOCKET_VALUE) {
            continue;
        }
        start_client_thread(client_sock);
    }

    close_socket(server_sock);
#ifdef _WIN32
    WSACleanup();
#endif
    curl_global_cleanup();
    return 0;
}