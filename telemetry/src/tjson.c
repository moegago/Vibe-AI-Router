#include "tjson.h"

#include <stdlib.h>
#include <string.h>

static const char *ws(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return p;
}

static const char *skip_string(const char *p) {
    for (p++; *p; p++) {
        if (*p == '\\' && p[1]) p++;
        else if (*p == '"') return p + 1;
    }
    return p;
}

static const char *skip_value(const char *p) {
    int depth = 0;
    p = ws(p);
    if (*p == '"') return skip_string(p);
    if (*p != '{' && *p != '[') {
        while (*p && !strchr(",]} \t\r\n", *p)) p++;
        return p;
    }
    while (*p) {
        if (*p == '"') { p = skip_string(p); continue; }
        if (*p == '{' || *p == '[') depth++;
        else if (*p == '}' || *p == ']') depth--;
        p++;
        if (depth == 0) break;
    }
    return p;
}

const char *tj_get(const char *object, const char *key) {
    size_t len = strlen(key);
    const char *p;
    if (!object) return NULL;
    p = ws(object);
    if (*p != '{') return NULL;
    p = ws(p + 1);
    while (*p == '"') {
        const char *name = p + 1;
        const char *end = skip_string(p);
        int match = (size_t)(end - 1 - name) == len && strncmp(name, key, len) == 0;
        p = ws(end);
        if (*p != ':') return NULL;
        p = ws(p + 1);
        if (match) return p;
        p = ws(skip_value(p));
        if (*p != ',') return NULL;
        p = ws(p + 1);
    }
    return NULL;
}

const char *tj_first(const char *array) {
    const char *p;
    if (!array) return NULL;
    p = ws(array);
    if (*p != '[') return NULL;
    p = ws(p + 1);
    return (*p == ']' || !*p) ? NULL : p;
}

const char *tj_next(const char *element) {
    const char *p = ws(skip_value(element));
    return *p == ',' ? ws(p + 1) : NULL;
}

int tj_string(const char *value, char *out, size_t size) {
    size_t n = 0;
    if (!value || *value != '"' || size == 0) return 0;
    for (value++; *value && *value != '"'; value++) {
        char c = *value;
        if (c == '\\' && value[1]) c = *++value;
        if (n + 1 < size) out[n++] = c;
    }
    out[n] = '\0';
    return 1;
}

double tj_number(const char *value, double fallback) {
    char *end;
    double d;
    if (!value) return fallback;
    d = strtod(value, &end);
    return end == value ? fallback : d;
}

int tj_bool(const char *value, int fallback) {
    if (!value) return fallback;
    if (strncmp(value, "true", 4) == 0) return 1;
    if (strncmp(value, "false", 5) == 0) return 0;
    return fallback;
}
