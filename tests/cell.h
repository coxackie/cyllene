#pragma once

#include "driver.h"

typedef struct {
    char *session, *request;
    GHashTable *events;
    GString *out, *err;
    gint64 busy, idle;
} Cell;

JsonObject *parse_object(const char *json);
const char *field(JsonObject *object, const char *name);
JsonObject *object_field(JsonObject *object, const char *name);
Cell *cell_new(JsonObject *event);
void cell_free(gpointer data);
G_DEFINE_AUTOPTR_CLEANUP_FUNC(Cell, cell_free)
void cell_add(Cell *cell, JsonObject *event);
guint count(Cell *cell, const char *kind);
JsonObject *one(Cell *cell, const char *kind);
const char *plain(Cell *cell);
void validate(Cell *cell, const char *status);
const char *match_output(Cell *cell, const char *expected, gboolean suffix);
