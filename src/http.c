#include "http.h"
#include "server.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static const struct {
    int code;
    const char *reason;
    const char *text;
} statuses[] = {
    { 200, "OK", "" },
    { 400, "Bad Request", "Некорректный запрос" },
    { 403, "Forbidden", "Доступ запрещён" },
    { 404, "Not Found", "Страница не найдена" },
    { 405, "Method Not Allowed", "Метод не поддерживается" },
    { 414, "URI Too Long", "Слишком длинный URI" },
    { 431, "Request Header Fields Too Large", "Слишком большие заголовки запроса" },
    { 500, "Internal Server Error", "Внутренняя ошибка сервера" },
    { 503, "Service Unavailable", "Сервер перегружен, попробуйте позже" },
    { 505, "HTTP Version Not Supported", "Версия HTTP не поддерживается" },
};

static const struct {
    const char *ext;
    const char *type;
} mime_types[] = {
    { "html", "text/html; charset=utf-8" },
    { "htm", "text/html; charset=utf-8" },
    { "css", "text/css; charset=utf-8" },
    { "js", "application/javascript; charset=utf-8" },
    { "json", "application/json" },
    { "txt", "text/plain; charset=utf-8" },
    { "xml", "application/xml" },
    { "png", "image/png" },
    { "jpg", "image/jpeg" },
    { "jpeg", "image/jpeg" },
    { "gif", "image/gif" },
    { "svg", "image/svg+xml" },
    { "ico", "image/x-icon" },
    { "webp", "image/webp" },
    { "swf", "application/x-shockwave-flash" },
    { "pdf", "application/pdf" },
    { "mp4", "video/mp4" },
    { "woff2", "font/woff2" },
    { "zip", "application/zip" },
};

static const char error_page[] =
    "<!DOCTYPE html>\n"
    "<html lang=\"ru\">\n"
    "<head>\n"
    "<meta charset=\"utf-8\">\n"
    "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n"
    "<title>%d %s</title>\n"
    "<link rel=\"stylesheet\" href=\"/style.css\">\n"
    "</head>\n"
    "<body class=\"error-page\">\n"
    "<main class=\"error-box\">\n"
    "<div class=\"error-code\">%d</div>\n"
    "<h1>%s</h1>\n"
    "<p>%s</p>\n"
    "<a class=\"button\" href=\"/\">На главную</a>\n"
    "</main>\n"
    "</body>\n"
    "</html>\n";

const char *http_reason(int status)
{
    for (size_t i = 0; i < sizeof statuses / sizeof statuses[0]; i++)
        if (statuses[i].code == status)
            return statuses[i].reason;
    return "Unknown";
}

static const char *status_text(int status)
{
    for (size_t i = 0; i < sizeof statuses / sizeof statuses[0]; i++)
        if (statuses[i].code == status)
            return statuses[i].text;
    return "";
}

static const char *mime_for(const char *path)
{
    const char *dot = strrchr(path, '.');
    const char *slash = strrchr(path, '/');
    if (dot && (!slash || dot > slash))
        for (size_t i = 0; i < sizeof mime_types / sizeof mime_types[0]; i++)
            if (!strcasecmp(dot + 1, mime_types[i].ext))
                return mime_types[i].type;
    return "application/octet-stream";
}

static void http_date(time_t t, char *buf, size_t cap)
{
    static const char wday[7][4] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    static const char mon[12][4] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                     "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    struct tm tm;
    gmtime_r(&t, &tm);
    snprintf(buf, cap, "%s, %02d %s %04d %02d:%02d:%02d GMT", wday[tm.tm_wday], tm.tm_mday,
             mon[tm.tm_mon], tm.tm_year + 1900, tm.tm_hour, tm.tm_min, tm.tm_sec);
}

static size_t build_header(char *out, size_t cap, int status, const char *ctype,
                           off_t clen, int keep_alive, const char *extra)
{
    char date[64];
    http_date(time(NULL), date, sizeof date);
    int n = snprintf(out, cap,
                     "HTTP/1.1 %d %s\r\n"
                     "Server: " SERVER_NAME "\r\n"
                     "Date: %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %lld\r\n"
                     "%s"
                     "X-Content-Type-Options: nosniff\r\n"
                     "Connection: %s\r\n"
                     "\r\n",
                     status, http_reason(status), date, ctype, (long long)clen,
                     extra ? extra : "", keep_alive ? "keep-alive" : "close");
    if (n < 0 || (size_t)n >= cap)
        return 0;
    return (size_t)n;
}

void http_req_reset(http_req_t *r)
{
    r->status = 0;
    r->keep_alive = 0;
    r->head = 0;
    r->fd = -1;
    r->off = 0;
    r->end = 0;
    r->length = 0;
    strcpy(r->method, "-");
    strcpy(r->target, "-");
    strcpy(r->version, "-");
}

size_t http_error(int status, http_req_t *r, char *out, size_t cap)
{
    char body[1024];
    int bl = snprintf(body, sizeof body, error_page, status, http_reason(status), status,
                      http_reason(status), status_text(status));
    if (bl < 0 || (size_t)bl >= sizeof body)
        bl = 0;

    if (status != 403 && status != 404)
        r->keep_alive = 0;

    const char *extra = NULL;
    if (status == 405)
        extra = "Allow: GET, HEAD\r\n";
    else if (status == 503)
        extra = "Retry-After: 1\r\n";

    r->status = status;
    r->length = bl;
    r->fd = -1;

    size_t hl = build_header(out, cap, status, "text/html; charset=utf-8", bl, r->keep_alive, extra);
    if (!r->head && hl + (size_t)bl <= cap) {
        memcpy(out + hl, body, (size_t)bl);
        hl += (size_t)bl;
    }
    return hl;
}

ssize_t http_find_end(const char *buf, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        if (buf[i] != '\n')
            continue;
        if (i + 1 < len && buf[i + 1] == '\n')
            return (ssize_t)(i + 2);
        if (i + 2 < len && buf[i + 1] == '\r' && buf[i + 2] == '\n')
            return (ssize_t)(i + 3);
    }
    return -1;
}

static int next_line(const char **p, const char *end, const char **line, size_t *len)
{
    if (*p >= end)
        return 0;
    const char *nl = memchr(*p, '\n', (size_t)(end - *p));
    if (!nl)
        nl = end;
    *line = *p;
    *len = (size_t)(nl - *p);
    if (*len > 0 && (*line)[*len - 1] == '\r')
        (*len)--;
    *p = nl < end ? nl + 1 : end;
    return 1;
}

static int is_tchar(int c)
{
    return isalnum(c) || strchr("!#$%&'*+-.^_`|~", c) != NULL;
}

static int is_token(const char *s, size_t len)
{
    if (len == 0)
        return 0;
    for (size_t i = 0; i < len; i++)
        if (!is_tchar((unsigned char)s[i]))
            return 0;
    return 1;
}

static int has_token_ci(const char *v, size_t vl, const char *tok)
{
    size_t tl = strlen(tok);
    for (size_t i = 0; i + tl <= vl; i++)
        if (!strncasecmp(v + i, tok, tl))
            return 1;
    return 0;
}

static void copy_escaped(char *dst, size_t cap, const char *src, size_t len)
{
    size_t o = 0;
    for (size_t i = 0; i < len && o + 5 < cap; i++) {
        unsigned char ch = (unsigned char)src[i];
        if (ch < 0x20 || ch >= 0x7f || ch == '"' || ch == '\\')
            o += (size_t)snprintf(dst + o, cap - o, "\\x%02X", ch);
        else
            dst[o++] = (char)ch;
    }
    dst[o] = 0;
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static int decode_path(const char *raw, size_t len, char *out, size_t cap)
{
    size_t o = 0;
    for (size_t i = 0; i < len; i++) {
        char ch = raw[i];
        if (ch == '?' || ch == '#')
            break;
        if (ch == '%') {
            if (i + 2 >= len)
                return 400;
            int h = hexval((unsigned char)raw[i + 1]);
            int l = hexval((unsigned char)raw[i + 2]);
            if (h < 0 || l < 0)
                return 400;
            ch = (char)(h * 16 + l);
            i += 2;
        }
        if ((unsigned char)ch < 0x20 || ch == 0x7f)
            return 400;
        if (o + 1 >= cap)
            return 414;
        out[o++] = ch;
    }
    out[o] = 0;
    return 0;
}

static int check_segments(const char *path)
{
    if (path[0] != '/')
        return 400;
    const char *s = path;
    while (*s) {
        while (*s == '/')
            s++;
        if (!*s)
            break;
        if (s[0] == '.')
            return 403;
        const char *e = strchr(s, '/');
        s = e ? e : s + strlen(s);
    }
    return 0;
}

static int errno_status(int e)
{
    switch (e) {
    case ENOENT:
    case ENOTDIR:
        return 404;
    case EACCES:
    case EPERM:
    case ELOOP:
        return 403;
    case ENAMETOOLONG:
        return 414;
    default:
        return 500;
    }
}

static int in_root(const char *real)
{
    if (g_cfg.root_len == 1)
        return 1;
    if (strncmp(real, g_cfg.root, g_cfg.root_len) != 0)
        return 0;
    return real[g_cfg.root_len] == '/' || real[g_cfg.root_len] == 0;
}

static int resolve(const char *path, char *real)
{
    char full[PATH_MAX];
    int n = snprintf(full, sizeof full, "%s%s", g_cfg.root, path);
    if (n < 0 || (size_t)n >= sizeof full)
        return 414;

    for (int pass = 0; pass < 2; pass++) {
        if (!realpath(full, real)) {
            if (pass == 1 && errno == ENOENT)
                return 403;
            return errno_status(errno);
        }
        if (!in_root(real))
            return 403;
        struct stat st;
        if (stat(real, &st) < 0)
            return errno_status(errno);
        if (S_ISREG(st.st_mode))
            return 200;
        if (!S_ISDIR(st.st_mode) || pass == 1)
            return 403;
        n = snprintf(full, sizeof full, "%s/index.html", real);
        if (n < 0 || (size_t)n >= sizeof full)
            return 414;
    }
    return 403;
}

size_t http_process(const char *buf, size_t len, http_req_t *r, char *out, size_t cap)
{
    http_req_reset(r);

    const char *p = buf;
    const char *e = buf + len;
    const char *line;
    size_t ll = 0;

    do {
        if (!next_line(&p, e, &line, &ll))
            return http_error(400, r, out, cap);
    } while (ll == 0);

    const char *sp1 = memchr(line, ' ', ll);
    if (!sp1)
        return http_error(400, r, out, cap);
    const char *tgt = sp1 + 1;
    const char *sp2 = memchr(tgt, ' ', (size_t)(line + ll - tgt));
    if (!sp2)
        return http_error(400, r, out, cap);
    const char *ver = sp2 + 1;
    size_t ml = (size_t)(sp1 - line);
    size_t tl = (size_t)(sp2 - tgt);
    size_t vl = (size_t)(line + ll - ver);

    copy_escaped(r->method, sizeof r->method, line, ml);
    copy_escaped(r->target, sizeof r->target, tgt, tl);
    copy_escaped(r->version, sizeof r->version, ver, vl);

    if (!is_token(line, ml) || tl == 0 || vl == 0 || memchr(ver, ' ', vl))
        return http_error(400, r, out, cap);

    int v11 = 0;
    if (vl == 8 && !memcmp(ver, "HTTP/1.1", 8)) {
        v11 = 1;
        r->keep_alive = 1;
    } else if (vl == 8 && !memcmp(ver, "HTTP/1.0", 8)) {
        r->keep_alive = 0;
    } else if (vl > 5 && !memcmp(ver, "HTTP/", 5)) {
        return http_error(505, r, out, cap);
    } else {
        return http_error(400, r, out, cap);
    }

    int is_get = ml == 3 && !memcmp(line, "GET", 3);
    int is_head = ml == 4 && !memcmp(line, "HEAD", 4);
    r->head = is_head;

    int host = 0;
    int has_body = 0;
    while (next_line(&p, e, &line, &ll) && ll > 0) {
        if (line[0] == ' ' || line[0] == '\t')
            return http_error(400, r, out, cap);
        const char *colon = memchr(line, ':', ll);
        if (!colon || !is_token(line, (size_t)(colon - line)))
            return http_error(400, r, out, cap);
        size_t nl = (size_t)(colon - line);
        const char *v = colon + 1;
        size_t vlen = (size_t)(line + ll - v);
        while (vlen > 0 && (*v == ' ' || *v == '\t')) {
            v++;
            vlen--;
        }
        while (vlen > 0 && (v[vlen - 1] == ' ' || v[vlen - 1] == '\t'))
            vlen--;

        if (nl == 4 && !strncasecmp(line, "Host", 4)) {
            if (host)
                return http_error(400, r, out, cap);
            host = 1;
        } else if (nl == 10 && !strncasecmp(line, "Connection", 10)) {
            if (has_token_ci(v, vlen, "close"))
                r->keep_alive = 0;
            else if (has_token_ci(v, vlen, "keep-alive"))
                r->keep_alive = 1;
        } else if (nl == 14 && !strncasecmp(line, "Content-Length", 14)) {
            if (!(vlen == 1 && v[0] == '0'))
                has_body = 1;
        } else if (nl == 17 && !strncasecmp(line, "Transfer-Encoding", 17)) {
            has_body = 1;
        }
    }

    if (v11 && !host)
        return http_error(400, r, out, cap);
    if (!is_get && !is_head)
        return http_error(405, r, out, cap);
    if (has_body)
        r->keep_alive = 0;
    if (tl > HTTP_URI_MAX)
        return http_error(414, r, out, cap);
    if (tgt[0] != '/')
        return http_error(400, r, out, cap);

    char path[PATH_MAX];
    int st = decode_path(tgt, tl, path, sizeof path);
    if (!st)
        st = check_segments(path);
    if (st)
        return http_error(st, r, out, cap);

    char real[PATH_MAX];
    st = resolve(path, real);
    if (st != 200)
        return http_error(st, r, out, cap);

    int fd = open(real, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return http_error(errno_status(errno), r, out, cap);

    struct stat sb;
    if (fstat(fd, &sb) < 0 || !S_ISREG(sb.st_mode)) {
        close(fd);
        return http_error(403, r, out, cap);
    }

    char extra[96];
    char mdate[64];
    http_date(sb.st_mtime, mdate, sizeof mdate);
    snprintf(extra, sizeof extra, "Last-Modified: %s\r\n", mdate);

    size_t hl = build_header(out, cap, 200, mime_for(real), sb.st_size, r->keep_alive, extra);
    r->status = 200;
    r->length = sb.st_size;

    if (r->head || sb.st_size == 0) {
        close(fd);
        return hl;
    }

    if ((size_t)sb.st_size <= cap - hl) {
        size_t got = 0;
        while (got < (size_t)sb.st_size) {
            ssize_t n = pread(fd, out + hl + got, (size_t)sb.st_size - got, (off_t)got);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0) {
                close(fd);
                return http_error(500, r, out, cap);
            }
            got += (size_t)n;
        }
        close(fd);
        return hl + got;
    }

    r->fd = fd;
    r->off = 0;
    r->end = sb.st_size;
    return hl;
}
