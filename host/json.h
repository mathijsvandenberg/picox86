/* json.h - tiny pull-style JSON reader: just enough for the test-suite files. */
#ifndef JSON_H
#define JSON_H

#include <stddef.h>

typedef struct {
    const char *p, *end;
    int err;               /* non-zero after the first syntax error */
} json_t;

void json_init(json_t *j, const char *buf, size_t len);

/* Objects:  json_obj_begin(); while (json_obj_next(j, key, cap)) { read value } */
int  json_obj_begin(json_t *j);                       /* 0 = ok */
int  json_obj_next(json_t *j, char *key, size_t cap); /* 1 = key read, ':' consumed */

/* Arrays:   json_arr_begin(); while (json_arr_next(j)) { read value } */
int  json_arr_begin(json_t *j);                       /* 0 = ok */
int  json_arr_next(json_t *j);                        /* 1 = another element follows */

long long json_int(json_t *j);
int  json_str(json_t *j, char *out, size_t cap);      /* 0 = ok; truncates to cap-1 */
void json_skip(json_t *j);                            /* skip any value */

#endif
