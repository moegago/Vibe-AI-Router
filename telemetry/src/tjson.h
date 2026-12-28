/* Tiny read-only JSON accessors: every function takes a pointer to a value inside the document. */
#ifndef TJSON_H
#define TJSON_H
#include <stddef.h>

const char *tj_get(const char *object, const char *key);     /* member value or NULL */
const char *tj_first(const char *array);                     /* first element or NULL */
const char *tj_next(const char *element);                    /* following element or NULL */
int tj_string(const char *value, char *out, size_t size);    /* 1 if value is a string */
double tj_number(const char *value, double fallback);
int tj_bool(const char *value, int fallback);

#endif
