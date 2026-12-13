/* json.c - tiny pull-style JSON reader. See json.h. */
#include <string.h>
#include "json.h"

void json_init(json_t *j, const char *buf, size_t len)
{
    j->p = buf;
    j->end = buf + len;
    j->err = 0;
}

static void ws(json_t *j)
{
    while (j->p < j->end && (*j->p == ' ' || *j->p == '\n' || *j->p == '\r' || *j->p == '\t'))
        j->p++;
}

static int peek(json_t *j)
{
    ws(j);
    return j->p < j->end ? (unsigned char)*j->p : -1;
}

static int expect(json_t *j, char ch)
{
    if (peek(j) != (unsigned char)ch) {
        j->err = 1;
        return -1;
    }
    j->p++;
    return 0;
}

int json_obj_begin(json_t *j)
{
    return expect(j, '{');
}

int json_obj_next(json_t *j, char *key, size_t cap)
{
    int ch;
    if (j->err)
        return 0;
    ch = peek(j);
    if (ch == '}') {
        j->p++;
        return 0;
    }
    if (ch == ',')
        j->p++;
    if (json_str(j, key, cap) || expect(j, ':'))
        return 0;
    return 1;
}

int json_arr_begin(json_t *j)
{
    return expect(j, '[');
}

int json_arr_next(json_t *j)
{
    int ch;
    if (j->err)
        return 0;
    ch = peek(j);
    if (ch == ']') {
        j->p++;
        return 0;
    }
    if (ch == ',')
        j->p++;
    else if (ch < 0)
        j->err = 1;
    return !j->err;
}

long long json_int(json_t *j)
{
    long long v = 0;
    int neg = 0, digits = 0;

    ws(j);
    if (j->p < j->end && *j->p == '-') {
        neg = 1;
        j->p++;
    }
    while (j->p < j->end && *j->p >= '0' && *j->p <= '9') {
        v = v * 10 + (*j->p++ - '0');
        digits++;
    }
    /* Tolerate a fraction/exponent by skipping it (not expected in our files). */
    while (j->p < j->end && (*j->p == '.' || *j->p == 'e' || *j->p == 'E' || *j->p == '+' ||
                             *j->p == '-' || (*j->p >= '0' && *j->p <= '9')))
        j->p++;
    if (!digits)
        j->err = 1;
    return neg ? -v : v;
}

int json_str(json_t *j, char *out, size_t cap)
{
    size_t n = 0;

    if (expect(j, '"'))
        return -1;
    while (j->p < j->end && *j->p != '"') {
        char ch = *j->p++;
        if (ch == '\\' && j->p < j->end) {
            ch = *j->p++;
            switch (ch) {
            case 'n': ch = '\n'; break;
            case 't': ch = '\t'; break;
            case 'r': ch = '\r'; break;
            case 'b': ch = '\b'; break;
            case 'f': ch = '\f'; break;
            case 'u': /* \uXXXX: keep ASCII, replace the rest */
                if (j->end - j->p >= 4) {
                    unsigned v = 0;
                    int k;
                    for (k = 0; k < 4; k++) {
                        char h = *j->p++;
                        v <<= 4;
                        if (h >= '0' && h <= '9') v |= (unsigned)(h - '0');
                        else if (h >= 'a' && h <= 'f') v |= (unsigned)(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') v |= (unsigned)(h - 'A' + 10);
                    }
                    ch = v < 0x80 ? (char)v : '?';
                }
                break;
            default: break; /* \" \\ \/ */
            }
        }
        if (out && n + 1 < cap)
            out[n++] = ch;
    }
    if (out && cap)
        out[n] = 0;
    return expect(j, '"');
}

/* Skips by scanning brackets, which is much faster than parsing the
 * large "cycles" arrays we do not need. */
void json_skip(json_t *j)
{
    int depth = 0;
    int ch = peek(j);

    if (ch == '"') {
        json_str(j, NULL, 0);
        return;
    }
    if (ch != '{' && ch != '[') { /* number, true, false, null */
        while (j->p < j->end && *j->p != ',' && *j->p != '}' && *j->p != ']' &&
               *j->p != ' ' && *j->p != '\n' && *j->p != '\r' && *j->p != '\t')
            j->p++;
        return;
    }
    while (j->p < j->end) {
        char c = *j->p++;
        if (c == '"') {
            while (j->p < j->end && *j->p != '"') {
                if (*j->p == '\\')
                    j->p++;
                j->p++;
            }
            j->p++;
        } else if (c == '{' || c == '[') {
            depth++;
        } else if (c == '}' || c == ']') {
            if (--depth == 0)
                return;
        }
    }
    j->err = 1;
}
