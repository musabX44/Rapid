#include "var_struct_map.h"
#include <stdlib.h>
#include <string.h>
#include "mem.h"

typedef struct VarMap {
    char *var;
    char *struct_name;
    struct VarMap *next;
} VarMap;

static VarMap *g_map = NULL;

/* Yeni kayit her zaman bas tarafa eklenir (en yeni kazanir); blok kapsami
   var_struct_map_mark/reset ile geri alinir. */
void var_struct_map_set(const char *var, const char *struct_name) {
    VarMap *new = malloc(sizeof(VarMap));
    new->var = strdup(var);
    new->struct_name = strdup(struct_name);
    new->next = g_map;
    g_map = new;
}

const char *var_struct_map_get(const char *var) {
    for (VarMap *m = g_map; m; m = m->next) {
        if (strcmp(m->var, var) == 0) return m->struct_name;
    }
    return NULL;
}

void var_struct_map_clear(void) {
    VarMap *m = g_map;
    while (m) {
        VarMap *nx = m->next;
        free(m->var);
        free(m->struct_name);
        free(m);
        m = nx;
    }
    g_map = NULL;
}

void *var_struct_map_mark(void) { return g_map; }

/* Blok bitince, bloktan sonra eklenen kayitlari at (eski gorunurluk geri gelir). */
void var_struct_map_reset(void *mark) { g_map = (VarMap *)mark; }
