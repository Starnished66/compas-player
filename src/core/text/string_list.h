#ifndef COMPAS_STRING_LIST_H
#define COMPAS_STRING_LIST_H

#include <stdlib.h>

/* Frees count strings and the array holding them. NULL is fine. */
static inline void string_list_free(char ** strings, int count) {
    for (int i = 0; strings && i < count; i++) free(strings[i]);
    free(strings);
}

#endif
